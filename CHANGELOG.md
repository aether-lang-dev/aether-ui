# Changelog

All notable changes to Aether UI are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [current]

### Added

- **Text drawn as outlines may go from the right** (`text_path` and its kin,
  in `vg`). A line with Hebrew in it comes out in the order it is read in, with
  its numbers, brackets and English words where they belong, where it was
  backwards. `text_paths_spans(txt, from, to, size)` says where a part of a
  line lies, and `face_with(cp, bold, italic)` finds a face that has a
  character. Letters that join (Arabic, Hindi) are not joined yet: `text_line`
  has the system draw those. Asked for by the Slint ports, for Concaet.
- **What an app is playing, and the media keys.** `now_playing(title, artist,
  album, cover, seconds)` and `now_playing_state(playing, position)` show it in
  Control Centre; `on_media_key() callback |key: string, at: float| { … }`
  hears "play", "pause", "stop", "next", "previous" and "seek"; and
  `now_playing_clear()` lets them go. macOS so far: elsewhere `now_playing`
  answers 0. In a spec the system is not told: `GET /now_playing`, `POST
  /media_key?key=seek&at=12.5`. Asked for by the Moi apps, for Sona.
- **SVG files: more of what they say is drawn** (`load_svg`, `load_svg_into`,
  the `icon` of a picture). Style sheets with `g.k > rect`, `rect:first-child`,
  `[data-a="1"]`, `:not(…)` and `!important`; a sheet or a `style` attribute
  now overrules `fill="…"` and the like, as in a browser, where it was the
  other way; `vector-effect="non-scaling-stroke"`; `context-stroke` in a
  marker; and on `<text>` `paint-order`, `textLength` and `writing-mode`.
- **The words of a `ui.markdown` page can be selected and copied**, a
  paragraph, heading, list item, table cell or piece of code at a time: each is
  one `richtext`. Code is copied as it was written, with no line broken to fit.
  Code inside a paragraph has no ground behind it any more. Asked for by Grove.
- **`richtext_add_span(h, words, style, rgb, to)`**: words with a style, a
  colour and a link at once. A `richtext`'s link, pointed at, says where it
  leads (GTK4, macOS, Win32), and on Android a tap calls `richtext_on_link`
  like everywhere else: it always opened the link.
- **`focus_within(w)`**: 1 when the keyboard focus is on a widget or inside
  it, which is what an app-wide Primary+C asks before it takes the key from
  selected words. Asked for by Grove.
- **A date field.** `date_field("Due", day) callback |day: int| { … }`
  (`ui/datefield.ae`) shows a date, and opens a month to choose another: by
  press, by the arrow keys, Page Up and Down and Home, with Today and Clear.
  A screen reader hears each day as a full date. Its arithmetic is
  `ui/month.ae`, which needs no widget and serves a calendar of another kind.
  From Schevana (MIT).
- **`overlay_beside_modal(win, card, anchor, side, align, on_dismiss)`**: a
  pop-up beside a widget that a press outside closes, with nothing dimmed
  (`overlay_material`'s new `"clear"`). `widget_window(w)` is the window a
  widget is in, and `sheet_color(sel, prop)` what the current sheet says.
- **What is drawn on a canvas can be found by name.** `canvas_semantics(cv)
  callback |all| { … }` says what the controls an app draws are, in the words of
  `ui.semantics`: role, name, state, value, place, what can be done with them.
  `canvas_on_semantics` hears what is asked of one. It is run only when somebody
  asks. The driver answers `GET /canvas/{id}/semantics`, does
  `POST /canvas/{id}/semantics/action?id=&do=`, refusing what is disabled, out
  of view or sealed, and finds widgets and drawn things alike by
  `GET /find?role=&name=`. The specs' client has `press("button", "Save")`.
  `apps/inspector` lists them under their canvas and marks those with no name.
  By example: `semantics_demo`. The list is after Moi's, as its ports set it out.
- **VoiceOver reads and works what is drawn on a canvas** (macOS). What
  `canvas_semantics` says is given to the system: each thing with its name, role,
  value, state and place, and its actions, which come to `canvas_on_semantics`.
  An app that already says what it draws needs no change. `semantics_live` has a
  message read out when it appears or changes. `canvas_semantics_told` says
  whether the system hears, which on Windows, iOS and Android it does not
  yet. A test sees what the system was given at
  `GET /canvas/{id}/semantics/system`, and has it work one with
  `uidriver.semantics_do_by_system`.
- **Linux screen readers read and work it too** (GTK4): each thing drawn is there
  on the accessibility bus with its name, role, value, state, place and actions.
  It costs nothing until the desktop has accessibility on. An app that already
  says what it draws needs no change.
- **What is drawn on a canvas can be worked from the keyboard**, everywhere: a
  canvas with a `canvas_on_semantics` is a Tab stop, the arrows, Home and End go
  from one thing to the next, Return and Space press it, Right and Left step a
  slider, and a ring shows where the keyboard is. A canvas with its own
  `canvas_on_key` is left alone. `canvas_semantics_at(cv)` says which,
  `canvas_semantics_keys(cv, how)` turns the ring or all of it off.
- **A board of cards in columns**, `ui.board`: `board() callback |id, card, wide|
  { … }` fills a card, `board_column` and `board_cards` say which are where, and
  `on_drop(b) callback |id, column, before| { … }` hears where one was dragged,
  or moved by Ctrl, Alt or Command with an arrow key. Cards are widgets with
  names, each column scrolls, and the focus and a screen reader follow a card
  that moves. `ui.lanes` has the arithmetic and needs no widget. By example:
  `board_demo`. From Schevana (MIT).
- **A list whose rows are each of their own height**, `ui.rowlist`:
  `row_list(60, count) callback |i, row| { … }`. Only the rows near the view are
  made, of any number, and what is being read stays where it is while rows above
  it are seen for the first time, grow, or are added. A list at its end stays at
  its end. By example: `rowlist_demo`. Asked for by the ChezMoi port.
- **A title bar without the system's buttons**, for an app that draws its own:
  `window_titlebar_buttons(win, 0)`, on macOS, Linux and Windows. The row then
  has the whole width.
- **A drawn line in any script**: `vg.text_line(x, y, size, "Hi 👋 there")`.
  What the outline font has is drawn as `text_path` draws it, and emoji,
  Japanese, Arabic and the like by the system's text; `text_line_width` measures
  it. By example: `text_line_demo`.
- **27 more icons** in `ui.icons`, from moi-icons: `ICON_PLAY`, `ICON_FOLDER`,
  `ICON_TRASH` and the rest. An icon may now have a part that is filled and a
  part that is stroked: `icon_fill(id)`, `icon_stroke(id)` and
  `icon_stroke_width(id)`; `icon_path(id)` is both. Given by moi's ports.
- **A title bar the app draws.** `window_titlebar(0, 44) { text("Sona"); spacer();
  btn("Share") callback { … } }`, first in a window, is its title bar: the
  system's close, minimise and zoom buttons stay, the row keeps clear of them,
  and dragging or double clicking it where no control is does what it does on
  the system's. macOS, Linux and Windows; a phone has none, and a Windows window
  with a menu bar keeps its own. `window_drag_area()` in any block lets it move
  the window. `window_own_titlebar` and `window_titlebar_room` are for a bar of
  another shape. Asked for by moi's Sona.
- **An AeVG scene is written as SVG, and an SVG is read as a scene.**
  `svg, left_out = scene_svg(scene)` nests the scene's `g()`s as they were made,
  with `css_id` as `id`, and says what SVG had no word for. `load_svg_into(svg)`
  reads one as shapes to be changed and written again; what there is no verb
  for stays as it was written. `css_style("font-weight: bold")` gives a shape
  or a `g()` any of SVG's properties that has no verb. Asked for by RexxAE.
- **`kept("hills", version) callback |at| { … }`** in a scene that is made again
  each frame: its shapes are made the first time, and when the version is
  another one. With it moi's Daybreak, its sky moving, went from 45% of a core
  to 31%. Asked for by moi.
- **A large picture drawn small and turned takes half the time**, which one that
  turns a little each frame pays every frame. And a colour written `rgb(…)`,
  or with an opacity, is read without a regex.
- **AeVG text turns with its `transform`** on every backend, and a text may have
  `<tspan>`s, or follow a path, in an SVG that is loaded.
- **More of SVG is read**: markers (arrow heads), CSS's filter functions, the
  size of a `<symbol>`, an `<svg>` inside another, `<switch>`, `display="none"`, `#rgba`, `stroke-miterlimit` on vg's
  own renderer, flags run together in an arc, character references.
- **`AETHER_UI_HEADLESS=window`: headless, with the windows up.** On Linux a
  headless window is never put up, so a test could drop nothing on it and no
  real key reached it; without the variable its dialogs and links opened for
  real. Now both: run it on a virtual screen. macOS and Windows take it as `1`.
  Asked for by Grove.
- **An SVG's drop shadows and colour filters are painted.** Of `<filter>` only a
  lone blur was; now also `feDropShadow`, `feOffset`, `feFlood`, `feMerge`,
  `feComposite`, `feBlend`, `feColorMatrix` and `feComponentTransfer`, in any
  order, so a shadow comes out however the program that wrote the file spells
  it. A filter with a step that is not among these leaves its element as it is.
  For drawings that are loaded; the converter's (`--transpile`) are as they were.
- **Pictures on the clipboard**: `clipboard_read_png()` gives a screenshot, or a
  picture copied in a browser or an editor, as a PNG's bytes whatever format
  the system holds it in, and `clipboard_write_png(png)` puts one there, on
  Linux, macOS and Windows. The driver has `/clipboard/picture`.
  `examples/clipboard`. Asked for by RexxAE.
- **An offscreen vg surface can be given back**: `offscreen_free(off)`.
- **Blend modes on a canvas and in vg.** `canvas_group_end_blend(c, alpha,
  "multiply")` lays a group down by one of the twelve modes of the W3C (screen,
  overlay, darken, lighten, color-dodge, color-burn, hard-light, soft-light,
  difference, exclusion), and `canvas_invert_rect` inverts part of a canvas. In
  vg, `blend("multiply")` in a shape's block or a `g()`'s, in vg's own renderer
  too. On macOS and iOS soft-light, and see-through color-dodge and color-burn,
  are Core Graphics' own and differ a little. ae2d's scene records do not carry
  a mode. `examples/blend_demo`.
- **Told when the app is put aside and taken up again**: `on_app_pause`,
  `on_app_resume` and `app_is_paused`: a phone gone to another app, a desktop
  app minimised or hidden. `POST /app/pause` and `/app/resume` on the driver.
- **Opened by a link of its own**: `on_open_link("folio")` gets `folio://...`
  links, those that start the app and those that come while it runs. On Linux
  and Windows, where the system starts a second copy for a link, that copy hands
  it to the first and ends. `IOS_LINK_SCHEME` and `ANDROID_LINK_SCHEME` claim a
  scheme in the phone builds; `docs/guide/app-links.md` has the rest, and
  `POST /app/link?url=` brings one in a test. `examples/applink_demo`.

- **A press can be passed on to a canvas that opened under it**:
  `canvas_pass_press(from, to)`. Its moves and its release then go to `to`, in
  its own units, so a menu opened by a press is chosen from by letting go.
  `examples/pressmenu_demo`. Asked for by Schevana.
- **A canvas over an engine's panel is clear on Windows too.** In a zstack, a
  canvas over a `native_view` hid the engine's picture behind its own ground; it
  now lets it through and blends over it, as on macOS, and still takes the
  pointer. The program's manifest must name Windows 8 or later (Aether's does
  from 0.1038.0). A headless `/screenshot` there shows the frame that
  `on_native_view_pixels` gives. `examples/enginepanel_demo` shows overlapping
  panels, raised and moved, on every desktop. Asked for by Schevana.
- **A frame view's pixels over the driver**: `GET /frameview/{id}/pixel?x=&y=`
  (`uidriver.frame_view_pixel`, `frame_view_size`) reads the frame on show,
  shared or copied, as `/gpuview/{id}/pixel` does a GPU view's.
  `examples/frame_view_demo` now lays a canvas over its view, as an app does for
  its text and the pointer. Asked for by Schevana.
- **What the person asked of their system**: `high_contrast()`,
  `reduced_transparency()` and `text_scale()`, and `on_accessibility_change`
  when one of them, or reduced motion, changes while the app runs. macOS has no
  text size to ask for (1.0); GTK and Android have no transparency setting (0).
  Asked for by the moi ports.
- **What a phone covers**: `safe_insets()` (its bars and cutout; the body is
  inside them already), `keyboard_inset()` (how much of the body's foot the
  software keyboard covers) and `on_insets_change`. All 0 on a desktop. Asked
  for by the moi ports.
- **An app's picture of its own window**: `save_window_png(path)` and
  `window_png_base64()`. Asked for by Schevana.
  New in the backend ABI for the three: `aether_ui_os_setting_check`,
  `aether_ui_watch_settings_impl` and `aether_ui_window_png_impl`. The driver
  steers the settings with `POST /settings`; `examples/settings_demo`.
- **An engine's frames shown on GTK4 with no copy: `ui.frame_view(w, h)`.**
  GTK4 has no window to give an engine, so `native_view` answers 0 there and a
  Vulkan renderer read every frame back into a canvas. A frame view takes an
  image in the GPU's memory, shared as a Linux dmabuf (`frame_view_show`), says
  which memory layouts it takes (`frame_view_layouts`) and when it has finished
  with each image (`on_frame_view_done`). Where the two cannot share one, or
  before GTK 4.14, it takes pixels (`frame_view_pixels`). `frame_view_available()`
  is 0 on macOS, Windows and Android, where an engine presents into a
  `native_view`. `/widgets` types it `frame_view`; `examples/frame_view_demo`.
- **Measuring text in the face it is drawn in, by name.**
  `ui.canvas_text_width(text, size, flags, family)` is the width of what
  `canvas_fill_text` draws given the same, and `vg.text_width`, `text_extent`
  and `ellipsize` take a family and flags after what they took. `ellipsize` no
  longer cuts inside a UTF-8 character. Asked for by the Slint ports.
- **The SVG loader draws masks, and clips and blurs on anything**: `mask`,
  `clip-path` and a `filter` that only blurs, on an `<image>`, a `<g>`, a
  `<use>` or a shape, one inside another. They were read for a few shapes and
  passed over elsewhere. A clip may be made of `<use>`s, what a drawing refers
  to may be defined after it, and a stylesheet inside `<defs>` is read. The
  selectors `>`, `+` and `:first-child` are still not.

- **AeVG's own renderer draws text in the system's own fonts**, whatever they
  are, where it knew a fixed list of places for DejaVu, Arial, Times and a few
  more. New in the backend ABI, on all five backends:
  `aether_ui_font_file_impl(family, flags, &face_index)`, the file (and the
  face in it, for a `.ttc`) a font-family stack is drawn from, from fontconfig,
  CoreText, DirectWrite or Android's font matcher. Nothing more is linked. The
  old list is still there for a file std.truetype cannot read (an `.otf`), and
  for a bold that exists only as a setting of a variable font. `text_path`
  type falls back to the system's face too, so a phone has outlines.
- **AeVG's own renderer finds a text's face by the names in its
  `font-family`**, the first one the machine can answer (`vg.text_face`):
  Arial, Helvetica, Times, Courier and Georgia, or on Linux the TrueType faces
  that stand in for them. It took only the kind of face from the list, so
  "sans-serif, Courier" was monospace. Fonts with CFF outlines (.otf) are
  read when built with Aether 0.1036.0 or later.
- **228 of the W3C's own SVG 1.1 tests, in `vg/test/w3c-svg11-testsuite`**
  (W3C's files under W3C's licences, unmodified; see its LICENSE.md). vg's
  rasteriser is scored on each against librsvg and `ci.sh` holds each to its
  score. They replace the 14 styling tests that were here and a set of 208
  drawings kept in another project, which the comparison script no longer
  looks for.
- **`apps/svg_bake`: an SVG baked into Aether source that needs only ae2d.**
  The SVG is read by AeVG's loader into scene records and written out by
  `ae2d.scenecode` as a module whose one function appends the picture to any
  ae2d scene, under any transform. A program with no SVG loader and no
  toolkit (a game on ae3d) then draws it; the loader stays here. Text and
  embedded pictures are not carried, and the tool says how many items it
  left out. ae2d's `tests/gpl/tiger.ae` (the Ghostscript tiger, 305 records)
  was made with it.
- **`GET /system` names the toolkit** (`"toolkit":"win32"`, `gtk4`, `appkit`,
  `uikit`, `android`), for a spec that holds one backend to its own event
  path. `examples/canvasover_demo` and its spec: a menu bar, a popup of
  buttons, a card of fields and a secondary click over AeVG scenes in a split
  view, as a drawing program has them.
- **AeVG's SVG loader draws `<image>`**: `vg.icon_open`, `load_svg` and
  everything on them (`ui.svg`, the icons) show an `<image>` whose `href` (or
  `xlink:href`) is a `data:` URI in base64 or a file's path (`file://` or
  bare), decoded by the toolkit (PNG, JPEG, GIF, BMP) once and kept with the
  drawing. `preserveAspectRatio` fits it inside (the default), stretches it
  (`none`) or covers the box (`slice`), centred; `image-rendering`,
  `opacity`, `transform` and a missing `width`/`height` (the picture's own
  size) are honoured. Nothing is fetched: an http(s) href draws nothing, as
  does anything that is not a picture, and the rest of the drawing is drawn.
  The drawing code for a raster element moved from `vg/module.ae` to
  `vg/grammar/raster.ae`, which `vg.image` and the loader share. Not yet: a
  `clip-path` or filter on the image, an alignment other than the middle, and
  the transpiler. `vg/test/test_loader.ae`. (RexxAE's Draw asked.)
- **`drag_cancelled()`**: in an `on_drag` callback's phase 2, 1 when the drag
  was called off and not let go: a second finger coming down on a touch
  screen (GTK4), the toolkit taking the touch away (GTK4's `cancel`, UIKit's
  cancelled pan, Android's `ACTION_CANCEL`), or the mouse capture lost to a
  dialog or Alt+Tab (Win32). Every drag that begins ends with one phase 2, as
  before, so no existing handler changes; one that commits on release can now
  leave a called-off drag undone. On GTK4 a touch taken away used to end the
  drag with no phase 2 at all. (RexxAE's Draw asked.)
- **Dashed strokes in AeVG**: `dash("6 3")` and `dash_offset(2.0)` in a
  shape's block (`vg.dash(node, "6 3")` by handle), and SVG's
  `stroke-dasharray` and `stroke-dashoffset` in the loader, the transpiler
  and the style cascade, inherited from a group as SVG has it. The pattern is
  SVG's: lengths of dash and gap in turn in the shape's own units, an odd
  count taken twice, each sub-path starting it again, a dash of 0 with a
  round cap a dot, a closed outline that ends in the dash it began with
  joined over its seam. The dashes are cut once in vg, from the flattened
  path (`flatpath.flat_dashed`), measured before the shape's transform, so
  the canvas, pixel, record and records backends are given the same pieces
  and no backend's ABI changed. A dashed circle, rectangle or line is drawn
  as a path; a filled, dashed shape is two calls (the fill, then the
  dashes). `vg/test/test_dash.ae`. (RexxAE's Draw asked.)
- **A menu bar can be taken away**: `detach_menu_bar(app)` and
  `detach_menu_bar_from_window(win)`, while the window is up, on GTK4,
  AppKit, Win32 and Android; `attach_menu_bar` puts one back, and now works
  with the window up on GTK4 too (it only took effect before the app
  started). `menu_bar_shown(win)` is the bar the window shows, read from the
  toolkit, and `GET /menubar?window=N` is the driver's reading of the same.
  On macOS the main menu goes back to the bare application menu, which the
  system always shows. (RexxAE's Draw asked.)

- **A GPU consumer of the scene records** (`deps/ae2d/ae2d/gpu.ae`), built to be
  run like the format it reads. It turns a scene into instances, one quad
  each, and asks nine operations of a device: `ae2d.gl` is that device on
  OpenGL 3.3 core or ES 3.0, in a context the host has current, and
  `ae2d.gpusoft` is it in plain memory, for a machine with no GPU and as
  the statement of what the shader works out. Rectangles (rounded or not),
  discs and rings are worked out in the shader, so one that moves, turns or
  changes colour costs its 112 bytes; paths, strokes, glyphs, gradients and
  pictures are tiles drawn by `ae2d.draw` and kept by what they are a
  picture of, so a frame after the first uploads nothing for what did not
  change shape. One program draws every kind: a run of items is one draw
  call. The device's picture is kept, so a frame is drawn by the scene's
  damage as on the CPU. An instance's fields are declared once
  (`gpu_layout`) and the OpenGL program is made from that declaration.
  `examples/gpuscene_demo` is a vg picture drawn this way in a `gpuview`.
  On the device in memory it is within 2 in 255 of the CPU's picture where
  tiles are used and within 17 on the curved edges the shader works out;
  `deps/ae2d/README.md` has the bounds, the numbers (the page at 1600 x 1200
  with its tiles kept: 0.49 ms against the CPU's 11.1 on the Mac, 3.6
  against 47.1 on an N100) and what is not written: a backdrop's blur is
  still read back and done on the CPU, and no device but OpenGL exists.
  `ae2d.scene` gains `scene_shape_hash`, `scene_path_hash` and
  `scene_paint_hash`; `ae2d.draw` gains `draw_tile` and `draw_clip_tile`;
  `vg.backend.records` gains `records_glyphs`. vg's canvases are drawn as
  they were.
- **A scene as records** (`deps/ae2d/ae2d/scene.ae`), a proposal built to be run:
  what to draw held as flat arrays (items of 64 bytes, with transforms,
  paints, clips and resources by index) that several consumers read.
  `ae2d.draw` draws them on the CPU, whole or only where the scene says it
  changed; `ae2d.batch` gives the sequence and the runs a GPU would draw;
  `ae2d.scenedump` prints them. Items are found by id from frame to frame,
  the damage is up to 8 rectangles, a group moves by one transform written,
  and `scene_at` finds the item under a point. `vg.backend.records` is a vg
  backend that keeps a scene this way, held byte for byte against
  `vg.backend.pixels`, which is untouched and still what vg draws with.
  `benchmarks/scene_bench.sh`; the trade-offs are in `deps/ae2d/README.md`.

- **A stall journal**: `ui.stall_watch(over_ms)`, or `AETHER_UI_STALLS=<ms>`
  with the driver, keeps the last 64 pieces of work that held the UI thread
  that long, with how long each took (`GET /debug/stalls?over=N`,
  `ui.stalls_json`, `ui.stall_count`). A `timer_once` block, a frame's
  `on_frame` blocks and a driver request are timed exactly and named; work
  the toolkit starts (a click, a layout, a draw) is seen as a 20 ms beat on
  the UI thread coming late and is `"ui thread"`: how long, not what. Shared
  code only: no backend changed. `examples/stall_demo` and its spec.
- **Key contexts, and keys in sequence.** `key_context(widget, "Editor
  mode=insert")` says what a panel is; `keymap_bind_when(km, keys, name,
  when)` binds one key or several in sequence where a predicate over the
  contexts from the window to the focus holds (`Editor && mode == insert`,
  `Workspace > Editor`, `!renaming`). The deepest match wins, then the
  nearest keymap, then the latest binding; `""` is a stop. A sequence's first
  key is held (`keymap_pending`, `keymap_on_pending`), and held keys that are
  not completed are replayed: as their own binding if they have one, else to
  `window_on_key`'s handlers, after a second on ui's clock or when another
  key comes. A text field keeps the keys that type. `key_context_pin` and
  `keymap_feed` are for an app whose focus and keys are its own.
  `ui/keys.ae` (pure) has the grammar; `tests/keycontext` (102 checks, no
  window) and `examples/keycontext_demo` (a window, the driver's keys).
- **A clock a test advances** (`AETHER_UI_CLOCK=manual`): `timer`,
  `timer_once`, `on_frame` and a vg scene's animations read one clock, which
  then stands still until the driver's `POST /clock/advance?ms=N` or
  `ui.clock_advance(ms)` moves it. Every timer due in the time given and a
  frame each 60th of a second have run when the call answers, in the order of
  their times. `GET /clock`, `ui.clock_mode()` and `ui.clock_now_ms()` say
  which clock it is and the time on it. Not held by it: the toolkits' own
  transitions, a `shortcut_chord`'s window, and what a backend times for
  itself. `examples/clock_demo` and its spec run both ways.
- **A live scene drawn by vg's own rasteriser redraws only what a frame
  changes.** Each drawing op's hash and pixel box are held against the frame
  before (`ae2d.damage`, `pixels_damage_begin`); the rectangle that differs
  is cleared and the ops reaching into it drawn again, to the byte what a
  full draw leaves (`test_pixels_property`). `vg_damage_frames(node)` counts
  a scene's frames that changed nothing, a part, everything. The page at
  1600x1200 on the Mac: 12.3 ms in full, 0.11 ms for a frame that changes
  nothing, 1.35 ms with one card recoloured. Scenes with live regions, and
  every scene by the toolkit's canvas, are drawn in full as before.
- **`ae2d` holds the whole of filling a shape**: `outline` (a polyline's
  fill and stroke, caps and joints), `paint` (one colour, linear and radial
  gradients, a row at a time), `surface` (premultiplied buffers, layers,
  pictures), `blur`, `pixmap` and `damage` beside `cover`, `flatten` and
  `masks`, each with its own test and none naming the toolkit or vg. No byte
  of the reference scenes changed in the move.
- **A live scene drawn by vg's own rasteriser keeps its regions' z order**: a
  `video_region`'s frame goes into the same buffer as the shapes, between the
  drawn regions below and above it, where it was put on the canvas over all
  of them. `vgpaint_demo` has a drawn region over a picture and asks for the
  pixels of each, both ways of drawing.
- **vg's own rasteriser draws serif text in a serif face** (`system_face_of`:
  DejaVu Serif; Times New Roman), for a family that says so and for a text
  with no family, which is serif on the canvas too. `svg_pixels` no longer
  chooses one bold font for a whole SVG. The corpus mean against librsvg is
  3.92, with 196 of 208 good.
- **vg's own rasteriser draws a radial gradient as the ellipse it is, from its
  focal point**: two radii, the turn of their axes, and `fx`/`fy`. It drew
  every one as a circle about its centre. The four `radial_ellipse_*` files
  score 0.0 to 0.1 against librsvg (3.9 to 37.5 before) and the corpus mean is
  4.52, with 195 of 208 good.
- **Even-odd fills go through the exact-area fill too** (`cover_row_rule`
  folds the running sum), and the sub-scanline filler is gone from
  `vg.backend.pixels`: one way to fill, under either rule. The budget showed
  it first (an even-odd scene looked at a sixth more pixels than the same
  shapes filled nonzero); the SVG corpus mean against librsvg is 4.88.
- **A budget for vg's own rasteriser**: `vg/test/budget_pixels.sh` holds each
  reference scene to the shapes it fills, the edges they are made of, the rows
  composited and the pixels looked at (`pixels_work`), in
  `budget_pixels.golden`. Exact and the same on every machine, so `ci.sh` can
  fail on a scene that came to cost more, which it cannot do on a time.
- **vg's own rasteriser works a gradient's colours out once a fill**, at 1024
  steps along it, and each pixel looks its colour up; a linear gradient steps
  along a row in place of a projection a pixel, and stores what it covers
  whole without a blend. A quarter off the gradient scene on a Mac mini, a
  level's difference in a pixel here and there (`trace_pixels.golden` is new).
- **`state_observe(a, b) callback { … }` and `state_unobserve(token)`**: an
  observer of one or two state cells that has an end. A `computed_s` lives as
  long as the program; a panel that follows a cell while it is open can now
  stop when it closes. Batched as `computed_s` is, and safe to stop from
  inside itself or inside a batch that had marked it.
- **`scene_refresh` draws a scene on screen once, not three times.** It
  flushed the scene before and after evaluating the bindings and then
  presented it, which flushes again; the first two were only to track shapes
  not yet drawn, and are skipped when every shape has been.
- **vg's own rasteriser keeps glyphs.** A filled text of ordinary size is put
  down glyph by glyph from masks made once for a face, a size and each quarter
  of a pixel its pen can sit at (`ae2d.masks`: found by a number, kept in two
  generations within 4 MB), in place of outlining and filling every glyph at
  every draw. A page of text at 400x300 is 2.4 times faster on a Mac mini. Its
  baseline now sits on a whole pixel row and each glyph on a quarter of a pixel
  across. Stroked text, text in a colour that is not whole and text above 64
  pixels are drawn from outlines as before.
- **`test_pixels_property`: a kept scene, changed and drawn again, is the
  scene made anew.** Forty scenes from seeds (more with `PROPERTY_SEEDS`), each
  given new colours, opacities and words after a first draw, against the same
  scene built in that state from the start: the same bytes. It also checks that
  it would see a shape left stale. For any cache to pass before it is trusted.
- **A live scene drawn by vg's own rasteriser is cut at its viewBox**, as the
  canvas cuts it, when the viewBox does not fill the canvas; and the buffers
  of a canvas that was resized are freed (`pixels_free`).
- **vg's own rasteriser draws text in the weight, slant and pitch asked for**:
  regular, bold, italic and monospace faces of the machine's own (DejaVu on
  Linux and FreeBSD, Arial and Courier New on macOS and Windows) through
  `vg.system_face`. Every text was in the one bold outline font. A program
  that chose its font (`use_font`) still gets that one for everything
  (`font_chosen`).
- **A shadow's blurred mask reaches vg's own rasteriser as bytes.** It was
  kept by its element as base64 and decoded on every draw. A page with a few
  cards at 1600x1200 took 42 ms on a Mac mini and takes 19; the pixels are
  the same.
- **A curve is cut into the chords its size asks for** (`ae2d.flatten`),
  on the toolkit's canvas and in vg's own rasteriser alike: a handful for an
  icon, dozens for a curve across a window, none further than a tenth of a
  pixel from the curve. It was 16 for every cubic and 4 for every curve of a
  glyph, too many for small shapes and visibly few for large ones. A context
  can say how many pixels a backend draws to a unit (`ctx_set_drawn_scale`),
  which the own rasteriser's live scenes do, so a screen of scale 2 gets the
  chords of its pixels.
- **`deps/ae2d/ae2d/`: the part of vg that stands by itself**, with nothing of the
  toolkit or of vg's scene in it (`ci.sh` keeps it so). Its first module,
  `ae2d.cover`, gives each pixel's exact covered area under the nonzero
  rule: a port of font-zy's rasteriser (MIT, `THIRD_PARTY_LICENSES.md`).
  `vg.backend.pixels` fills with it in place of four sub-scanlines a row:
  strokes two to three times faster, edges exact, and a scene moved by whole
  pixels now moves to the byte. Even-odd fills stay on the sub-scanlines.
- **vg's own rasteriser is handed geometry as numbers.** A path's flattened
  points reach `vg.backend.pixels` as the floats `shape_path` made, as the
  canvas backend already had them, and a text's glyph outlines as the polypath
  they are. Both went as text, parsed again on every draw: a page of drawn
  text took 25 ms on a Mac mini and takes 2.4. Glyph outlines are no longer
  rounded to a tenth of a unit on the way, and a path's points no longer to
  six digits, so its pixels differ from before by a level here and there
  (`trace_pixels.golden` is new; the SVG scores are the same).
- **A live `vg()` scene can be drawn by vg's own rasteriser**: `AETHER_UI_VG=own`
  in the environment, or `vg_renderer("own")` from `vg.live`, has
  `vg.backend.pixels` draw it at the screen's pixel scale and gives the canvas
  one picture, the same bytes on every platform. The toolkit's canvas stays
  the default; `vg_renderer_effective(node)` says which draws a scene.
  `pixels_set_scale` is the backend's part of it. `vgpaint_demo`'s spec runs
  both ways in `ci.sh`. `docs/design/own-rasteriser.md` has what it does not
  yet do as the canvas does (text in one face, above all).
- **vg's own rasteriser is measured and pinned.** `vg/test/scenes.ae` has eight
  reference scenes built from numbers alone. `benchmarks/vg_bench.sh` times
  `vg.backend.pixels` on each at three sizes (`benchmarks/vg_bench_results.md`
  has the Mac, Linux and Windows numbers, and what they say).
  `vg/test/trace_pixels.sh` checks a checksum of each against
  `trace_pixels.golden`: the same bytes on arm64 and x86-64, clang and gcc,
  -O0 and -O2, with and without AVX2 and FMA. `test_pixels_invariants` checks
  that a scene drawn twice is the same bytes and that one moved by whole
  pixels moves. `ci.sh` runs the trace at -O2 and -O0, and the invariants.
- **vg's own rasteriser is scored against librsvg**, apart from the toolkit's
  canvas: `vg/test/svg-score-pixels.py` (`svg_pixels.ae` draws an SVG with no
  toolkit). The vendored files are held to `svg-scores-pixels.csv` in `ci.sh`
  where librsvg and Pillow are; the 208-file corpus scores 193 good, 8 ok and
  7 diff, mean 5.21 (`svg-scores-pixels.md` has the files it draws worse).
- **`clipboard_cut_files(paths)` and `clipboard_files_cut()`**: files cut, not
  copied, in this app, in Explorer, or in a Linux file manager. A paste can then
  move them. In a spec, `/clipboard/files?paths=…&cut=1` and `/clipboard/files/cut`.
- **The driver's `?mods=` on `/widget/{id}/secondary_click`** (and on every
  other POST) is now said where the route is described, and `secondary_demo`
  checks it: Shift with a right click.
- **The driver's arrows, Home and End reach a focused canvas** by
  `/window/key` on every platform, as on Windows, unless a key handler claims them.
- **The driver's `/canvas/{id}/double_click` and `/secondary_click`** are
  `dblclick` and `rightclick`, by the names a widget's have.
- **`drag_files(paths)`**: inside an `on_drag` callback, the drag becomes one
  of files, to be let go in Finder, Explorer or Files. For what `draggable`,
  one file a widget, cannot say: several at once, or whichever row of a grid
  was pressed. Not on phones. `dragout_demo`.
- **`on_pinch(widget) callback |scale, x, y|`**: two fingers spread or closed
  over a widget, and on Linux and Windows Ctrl with the wheel. Not on Android
  yet. The driver's `POST /widget/{id}/pinch`.
- **`richtext(wrap) { … }`**: a label with several kinds of words in it, by
  `span("12 files", "bold")`, `span_color` and `span_link`. It wraps, is
  selected and is copied as one text. A link opens, or calls
  `richtext_on_link`. The driver reports
  `spans`, and `POST /widget/{id}/follow?i=N` follows a link.
  `richtext_demo`.
- **`file_icon_rgba(path, px)`** and **`image_thumbnail(path, max_px)`**: the
  system's icon for a file, and a picture file made small, as pixels to draw on
  a canvas; **`png_base64(pixels, w, h)`** makes them what a grid's
  `cell_icon` takes. A thumbnail is read small where the format allows, off the
  UI thread if wanted, and never fetches a file that is only in the cloud.
  Android has thumbnails only. `fileicon_demo`.
- **Tabs that come and go**: `tab(tv as int, "Notes") { … }` adds a page to
  tabs already built, and `tab_remove`, `tab_move`, `tab_set_title`,
  `tab_title` and `tab_count` do the rest. The page showing stays the one
  showing. The driver reports `tabTitles`.
- **`open_with(path, app)`** opens a file with a chosen app on macOS, Linux and
  Windows. The driver's `/opened_urls` has it.
- **`drop_position()`**: inside `on_file_drop`, where in the window the files
  were let go, to compare with `widget_shown_rect`. The driver's
  `/window/filedrop` takes `x=` and `y=`.
- **`text_anchor` places a button's words too** ("start", "middle", "end"): a
  sidebar's row is a button with its words at the start.
- **`onkey()` in a one-line field's block**, as in a textarea's: it hears a key
  before the field types it, and 1 keeps the key from the field.
- **`pixel_scale(h)`**: the screen's pixels to one unit of width, for a picture
  made a pixel each.
- **`datagrid_set_hidden(g, 1)`** hides a grid and gives up its room.
- **The driver's `shown`** on every widget: `visible` is the widget's own, and
  `shown` is false for what is in a hidden box. `uidriver.type_key(combo)`
  types a key into what has the focus, and `wait_text_of` waits for a text.
- **`window_may_close(win) callback`: asked before a window closes** by its
  close button, its keys, Quit on macOS or Back on Android; 0 keeps it, for an
  app with work not yet saved.
- **Files on the clipboard**: `clipboard_write_files(paths)` and
  `clipboard_read_files()`, as a file manager's Copy and Paste have them, on
  Linux, macOS and Windows; and **`reveal(path)`** shows a file in Finder,
  Explorer or the Linux file manager. The driver has `/clipboard/files`.
- **`on_middle_click(widget) callback |x, y|`**, and **`window_on_nav(win)
  callback |dir|`** for a mouse's back (-1) and forward (1) buttons. The driver
  has `/widget/{id}/middle_click` and `/window/nav?dir=back`.
- **Menus inside menus**: `submenu("Export as") { … }` in a menu's block, or
  `menu_add_menu(parent, child)`, as deep as needed. A Linux tray menu still
  shows its first level only. `submenu_demo`.
- **Check marks on menu items**: `menu_item_set_checked(menu, label, on)`, and
  `command_bind_checked(cmd, state)` or `command_set_checked(cmd, on)` for
  every menu item of a command. `GET /menus`
  has `submenus` and `checked`.
- **`menu_popup_at(menu, widget, x, y)`**: a menu at a place in a widget
  (Android opens it at the widget). `GET /popup` has `x` and `y`.
- **A scrollview's place**: `scrollview_pos(h)`, `scrollview_range(h)`,
  `scrollview_scroll_to(h, y)` (lines just added count, so a large y shows the
  end), `scrollview_on_scroll(h) callback |pos: int, range: int|`, and
  `scrollview_bar(h, 0)` for an app that draws its own bar. The driver reports
  `value` and `max` on a scrollview and takes `set_value?v=N`. `drawnbar_demo`.
- **Canvas text can be turned**: `canvas_fill_text_turned(cv, degrees, …)` and
  `canvas_stroke_text_turned`, clockwise about the text's start.
- **`canvas_width(cv)` and `canvas_height(cv)`**: a canvas's size now.
- **`set_appearance("light" | "dark" | "system")`: an app chooses its own
  appearance**, whatever the system's, for every window and sheet it has and
  will open. Buttons, fields and their hints, scroll bars, menus and title bars
  take it, `is_dark_mode()` answers it, and `use_styles_pair` and
  `on_appearance_change` go over with it; the system's own changes are left
  alone until it is "system" again. `chosen_appearance()` reads it back, and the
  driver's `GET /appearance` has it as `chosen`. On Android it needs version 12;
  before that only `is_dark_mode()` and the app's sheets follow. `appearance_demo`.
- **A datagrid is dark in a dark app**, and takes a sheet's colours: rules for
  the classes `aui-grid-cell`, `aui-grid-frozen` and `aui-grid-selected`, beside
  `aui-grid-header` and `aui-grid-grip`. Its cells were white and its selection
  pale whatever the rest of the window.
- **`datagrid_cell_icon(g, size)`, `cell_icon(size)` in the grid's block**: a
  small picture at the left of a cell with the cell's text beside it, as a file
  list has. Its text moves over only where there is one, on top of the indent
  its style gives; `datagrid_fit_col` and `datagrid_fit_row` leave room for it.
  `datagrid_cell_picture` still fills the cell. `datagrid_demo`'s "Icons" and
  its spec show it.
- **`backdrop_blur(blur)`: frosted glass, for any AeVG shape.** What was drawn
  before the shape on its canvas is blurred inside its outline, under the
  shape's own translucent fill. All five backends and the offscreen one; run
  on GTK4, macOS, Windows and the iOS simulator. `examples/glass_demo` and its
  spec show it.
- **`image_mask(rgba, w, h)`, `image_mask_bytes`**: a `vg` image shown only
  where another picture has ink. Same places.
- **File dialogs told which files to offer, and to let several be chosen**:
  `open_file_types(title, folder, "Pictures: png jpg | Text: txt md")`,
  `open_files(...)`, which returns a list of paths, and `save_file_types(...)`,
  which gives a bare name the chosen group's extension. All five backends; the
  real dialogs run on GTK4, macOS and Windows, answered by a queued path on
  iOS, not compiled for Android. `GET /prompts` lists the types asked for.
  `prompt_demo` and its specs show them; `maerkdown` uses them.
- **The device: `keep_screen_on(on)`, `screen_kept_on()`, `battery_level()`,
  `plugged_in()` and `haptic(kind)`.** The display held on while something is
  shown; the battery's charge, -1 for none; a tap felt by the hand on a phone
  or a Mac's trackpad. Each says what the platform did, not what was asked.
  The driver's `GET /system` shows them, and `POST /system?battery=15&plugged_in=0`
  gives the app another battery. `device_demo` shows them.
- **`clipboard_write` says whether the text is on the clipboard**, 1 or 0; on
  Windows it waits a moment for a program that has the clipboard open.
- **`vg.icon`: an SVG in a box, in one colour.** `save = icon_open(svg_text)`
  reads it once; `icon(save, x, y, w, h) { fill("#2563eb") }` draws it as
  shapes, sharp at any size, all in that colour whatever the SVG says of its
  own, or in its own colours with no `fill`. A see-through colour or
  `opacity` is the whole icon's. `vgicon_demo` shows it.
- **`vg.image` turns.** A picture under `rotate`, a mirroring or a slant is
  drawn so, with its fit and mask, on every backend; it was drawn unturned.
- **A window's events, size and state.** `window_on_close(win, cb)` hears a
  window close however it is closed; `window_on_resize(win, cb)` its content's
  size; `window_is_open`, `window_min_size`, `window_minimize`,
  `window_maximize`, `window_restore`, `window_fullscreen`, `window_state`,
  `window_keep_on_top` and `window_is_on_top` do as they say. `win` is 0 for
  the main window, else `window_create`'s. All five backends; run on GTK4,
  macOS and Windows. GTK 4 can not keep a window on top, and says so. The
  driver's `GET /windows` has each window's state, size and least size.
  `windowstate_demo` and its spec show them.
- **`canvas_render_range_rgba` on Windows** (GDI+), so `ui.frames` keeps a
  frame that has not changed there too, instead of drawing it at every paint.
  A range that stops inside a group now shows what the group has so far, on
  every backend.
- **`zstack_raise(h)`: a zstack's child above the others.** It keeps its
  place, its state and the keyboard, so panels that overlap can come forward
  when they are clicked. All five backends; run on GTK4, macOS and Windows,
  compiled for iOS. From Schevana (MIT), whose desktop's windows are a
  zstack's children. `examples/raise_demo` and its spec show it.
- **`vg.nodes_publish(canvas, json)` and `vg.nodes_wanted()`**: a canvas drawn
  with no scene behind it can answer the driver's `GET /canvas/{id}/nodes`.
  From the Slint ports. `canvasresetclip_demo` and its spec show it.
- **`canvas_waits_for_focus(cid)`: a canvas that takes text and doesn't take
  the keyboard by itself.** One with a key or text handler has it as soon as
  it is on screen, so of several drawn fields the last one had it. All five
  backends; run on GTK4, macOS and Windows, compiled for iOS. From Schevana.
  `canvasinput_demo` and its spec show it.
- **`AETHER_UI_OPT` for `build.sh`**: how the C is optimised, `AETHER_UI_OPT=-O2
  ./build.sh app.ae` for an app that does real work of its own. Unset, macOS,
  Linux and FreeBSD build at `-O0` as before, and Windows at `-O2`.
- **`ui.markdown`: a Markdown document as a page to read.** `markdown(src,
  folder)` in any container: headings, lists in lists, quotes, code, tables,
  links and local pictures, laid out again when its width changes. Links go to
  `markdown_on_link` as written, for the app to judge; nothing is fetched and
  HTML tags are dropped. `ui.mdtext` is the reader by itself, with no widget.
  From Grove. `examples/markdown_demo` and its spec show it.
- **Maerkdown: backslash escapes and coloured highlights.** `\++` is two plus
  signs, `=={red}words==` a red highlight (seven colours). Saving no longer
  loses a marker that closes nothing (`C++` became `C`) or one inside code.
- **Four things moi has, in ui.** moi (github.com/moi-meta/moi, MIT) is a
  self-drawn toolkit on Chez Scheme; ten of its apps were ported to Aether,
  and these are what the ports had to write for themselves.
  - **`ui.motion`: a value on its way that can be sent elsewhere without a
    jolt.** A `Track` is a number, its speed and its goal; `spring(hz,
    damping)` and `tween(seconds, easing)` say how it gets there;
    `track_retarget` sends it somewhere new from where it is, a spring
    keeping the speed it has; `track_advance(t, dt)` says where it is `dt`
    later. A track is worked out from where it set out, so late and skipped
    frames cost nothing. `marquee_offset` slides a line too long for its
    box. Pure, for anything that draws for itself.
  - **`ui.formrules`: which fields of a form are wrong, and what to say.**
    `check_required`, `check_max_length` and `check_that` put a field's
    rules to a check; `form_error(f, key)` is the field's one message, that
    of its first rule to fail, and `form_error_key_at` gives the fields that
    are wrong in the order they were checked. Pure: native fields, drawn
    ones and a test with no window use the same rules.
  - **`background_keyed(key, owner, work, done, dropped)`: only the latest
    answer is shown.** Work started under a key cancels the work already in
    flight under it, so a search that looks up at each keystroke never
    paints an old answer over a new one. `background_keyed_cancel(key)`
    stops it with nothing in its place. On `background_for`, whose owner
    and cancel rules it keeps.
  - **`scheme_derive` and `scheme_contrast_issues`.** `scheme_derive(base)`
    is a colour scheme with every role of another, to be changed with
    `role()`: a light theme said as the dark one with some of it said
    again. `scheme_contrast_issues(sc)` counts the pairs `scheme_sheet`
    draws that cannot be read (4.5 for text, 3 for an edge) and
    `scheme_contrast_issue(sc, i)` names each: "accent on surface: 2.87,
    needs 4.5". `ui.contrast` has the arithmetic, `contrast_ratio(a, b)`,
    for colours that are not in a scheme.
  Gated by `tests/pure_helpers/test_motion` (its figures are moi's own, run
  in its Scheme), `test_formrules`, `test_contrast`, `tests/background_keyed`
  and `tests/scheme_contrast`.
- **AeVG: `clip_rect(x, y, w, h)`** clips a shape, or everything in a `g()`,
  to a rectangle, with no `<clipPath>` to register and name.
- **Where a widget is: `widget_rect` and `widget_shown_rect`.** A widget's
  place in its window, and the part of it that shows once scroll views and
  the window have cut it, on all five backends. With `on_drag` they say what
  a drag was let go over, which an app could not find out. `datagrid_cell_at`
  says which cell a press on a grid's widget is in, so rows can be dragged.
  `examples/dropon_demo` and its spec show all three. The driver's
  `/widget/{id}/drag` takes `mods=N`, as its click does. Asked for by Grove.
- **AppKit: a click that slips by a point is still a click** on a widget
  inside one with `on_drag`. The drag used to begin at the first point of
  movement and take the press with it; it begins at three.

- **What a scroll is measured in: `scroll_in_points()` and
  `scroll_natural()`.** Asked inside a `canvas_on_scroll` callback, they say
  whether its delta is a trackpad's, in points, or a wheel's, in steps, and
  whether the user scrolls "naturally", so an app that moves a page by a
  scroll moves it as far and the way the platform's own views do. AppKit and
  GTK 4.8 tell points from steps; elsewhere a delta is in steps, as it was.
  The driver's `/canvas/{id}/scroll` takes `points=1` and `natural=1`, and
  every `/canvas/{id}` event takes `mods=N`, as a widget's click does, so a
  spec can press Ctrl+Z on a canvas.

- **Every golden is checked in light and in dark.** The golden gallery's
  spec runs its check in light, switches the app to dark through the
  driver's `POST /appearance`, and checks again. The four fixed scenes must
  match the same goldens in both modes; a new themed canvas, drawn from a
  light and a dark colour scheme with `scheme_for_mode`, must match
  `tests/goldens/shared/themed-light.sig` or `-dark.sig`. Those two are
  shared by every backend, because the scene is rectangles on the
  signature's cell grid with no antialiased edge. Blessed on AppKit; GTK
  matches them unchanged. After TokitoUI's testing (MIT; toolkit-envy T10).

- **A toolbar the keyboard reaches as one Tab stop: `toolbar`.**
  `toolbar("Format") { btn(…); btn(…) }` is a row of actions (and
  `toolbar_vertical` a column) that Tab enters on its active control and
  leaves on the next Tab. The arrow keys move across it and wrap, a
  disabled control is passed over, Home and End jump to the ends, and it
  reports the "toolbar" accessible role on every backend. It is built on
  `set_focusable`, `focus` and `on_key`. `examples/toolbar_demo` and its
  spec check it on AppKit and GTK.
- **Keycaps: `kbd`.** `kbd("Primary+K")` shows a shortcut as keycaps, one
  per key, spelt as the platform's menus spell it (Cmd on macOS, Ctrl
  elsewhere). A screen reader reads the row once, as the combo.
- **Quiet surfaces: `quiet_surfaces(scheme)`.** One call that turns
  decorative edges (dividers, the "card" class's border) down to a soft
  grey for the scheme's mode, through a new "surface_edge" role, and leaves
  the edges of controls as they are.
- **A recipe for an inline notice** in `docs/guide/by-task.md`: a refused
  action said in one quiet line with Dismiss, instead of an alert. These
  four follow TokitoUI (MIT; toolkit-envy T9).

- **Three pure helpers: `ui.pagination`, `ui.avatar`, `ui.civildate`.**
  Arithmetic an app would otherwise write itself, in modules that import no
  widget and link no backend. `pagination_len` and `pagination_at` say
  which page numbers and gaps a pager shows around the current page, always
  the same number of items so the pager keeps its width. `initials` gives
  two letters from a name or an email ("ada.lovelace@x.dev" is "AL") and
  `avatar_color` a stable 0xRRGGBB from an eight-colour palette that carries
  white text. `ui.civildate` is calendar arithmetic on a date held as an int
  (days since 1970-01-01): year, month and day, weekday, ISO week, adding
  months and years with the day clamped, ISO text. Ported from TokitoUI
  (MIT; toolkit-envy T7) and checked against its Rust: identical output over
  a grid of pager inputs, 405 avatar seeds and 1.6 million days, and its own
  tests are ported as `tests/pure_helpers`, run by `ci.sh`.
- **A number field that reports on commit: `numberfield`.**
  `numberfield(min, max, step, value) callback |v: float| { … }` is a number
  typed or stepped that the program hears only on commit (Return, the focus
  leaving, an arrow), never per keystroke, so it saves once. Text that is
  not a number puts the last value back, a number out of range is clamped,
  and the value is rounded to the digits the step implies (0.25 shows two;
  `numberfield_digits` sets them). `numberfield_set`, `numberfield_value`
  and `numberfield_range` set and read it without a callback. Native on
  every backend: GtkSpinButton, NSTextField with an NSStepper, Win32's EDIT
  with an UPDOWN, UITextField with a UIStepper, Android's EditText with two
  buttons; the rules are shared in `aether_ui_numberfield.h`. The driver
  reports the typed text, value, range, step, digits and commits, and its
  `set_text` types without committing. `examples/numberfield_demo` and its
  spec check it on AppKit and GTK. Win32 and UIKit are compiled and linked,
  not run; Android is syntax-checked only. After TokitoUI's `number_input`
  (MIT; toolkit-envy T5).
- **Popovers beside what they belong to: `overlay_beside`.**
  `overlay_beside(win, content, anchor, "bottom", "center")` opens an overlay
  beside a widget: on the side asked for, flipped to the opposite side when
  that overflows the window less, and shifted along the edge to stay 8 px
  inside it while still meeting the anchor. `overlay_beside_rect` does the
  same beside a rect or a point (a caret from `textarea_point`, a pointer
  position), `overlay_side` says which side it took, and `place` is the
  placement itself, pure, for a surface an app draws: it also cuts the size
  to the room left, which is how a list knows how tall it may be. Ported
  from TokitoUI's `engine/placement.rs` (MIT; toolkit-envy T4). Each
  backend reports the anchor's rect, the host's size and the content's
  natural size in the overlay's own coordinates. `examples/popover_demo` and
  its spec check the geometry on AppKit and GTK; `tests/place` checks the
  collisions headlessly. Win32 and UIKit are compiled and linked, not run;
  Android is not compiled here.
- **Reduced motion follows the OS: `reduced_motion()`.** Transitions,
  overlay enter and exit tweens and vg's `behavior` snap to their end state
  when the person has asked their system for less motion: Reduce motion on
  macOS and iOS, Reduce Animation (`gtk-enable-animations`) on GNOME, "Show
  animations" off on Windows, Remove animations on Android. Before, only
  `AETHER_UI_NO_ANIMATION`, a switch for specs, did this. That switch still
  works, `AETHER_UI_REDUCED_MOTION=0|1` overrides the OS for one process, and
  `reduced_motion()` lets an app still its own motion (a spinner, a pulsing
  placeholder); `os_reduced_motion()` is the OS setting alone. The driver
  reports both at `GET /appearance` and steers it with
  `POST /appearance?reduced_motion=N` (toolkit-envy T2, from TokitoUI's
  `motion::reduced`). ci.sh Phase 5h3 turns animations off in a GTK
  settings.ini and checks the app follows it; the Android getter is not yet
  compiled here (no Android sysroot).
- **A command palette over every command: `command_palette(accel)`.** Each
  `command()` is now registered as it is made, so one line,
  `command_palette("Primary+Shift+P")`, puts on a key a search field over all
  of them. Rows are ranked by how well their labels match, each showing its
  key. Up and Down move the highlight while the caret stays in the field,
  Return runs it, a click runs a row, and Escape clears the query and then
  closes. A disabled command is listed greyed and never runs.
  `command_keywords(cmd, "exit close")` adds words a command is found by.
  `command_palette_open`, `_close`, `_is_open`, `_highlighted` and
  `_placeholder` round it out. The ranking, `palette_score`, is a port of
  TokitoUI's fuzzy matcher (MIT, Copyright (c) 2026 TokitoAI; licence in
  `ui/LICENSE-tokito-ui`). `examples/palette_demo` with its spec, and the
  headless `tests/palette_score`. Toolkit-envy Round 7 (T1).

- **The driver reports whether the OS has a window on screen: `GET /windows`
  gains `"mapped"`.** `live` said a window exists and is not closed; an app
  test that wanted to know the window system had actually shown it had to
  enumerate windows through X11, Win32 and AppKit itself. `mapped` is that:
  true when the OS shows the window, false for a window that exists and was
  never presented (`AETHER_UI_HEADLESS` realizes without mapping) or was
  hidden, `null` where a backend cannot tell. Behind it, a backend hook
  `aether_ui_window_mapped_impl(win)` (1, 0, or -1 unsupported): GTK4 reads the
  window's mapped state, AppKit `isVisible` (ordered onto the screen, not
  occlusion), Win32 `IsWindowVisible`, UIKit "not hidden, scene in the
  foreground", Android "mounted" (the same as `live` there). `multiwindow_demo`
  specs it windowed (mapped) and headless (live, not mapped).

- **`picker_set_selected` and `picker_get_selected`: choose a picker's item
  from code, and read the choice back.** `picker_set_selected(picker, index) ->
  picker` shows the item and runs the picker's on-change callback once, with
  the new index, when it is a CHANGE of selection, on every backend: the
  handler is the one place that reacts to a selection, whoever made it. The
  item already selected runs nothing, an index outside the items is ignored,
  and `picker_add` runs nothing. `picker_get_selected(picker)` answers the
  0-based index, or -1 when the picker has no items. The backends already
  carried both functions; only `picker` and `picker_add` were exported, and
  they disagreed on the callback: the drawn picker on GTK4 and AppKit did not
  run it (the driver's `set_value` ran it for them), UIKit and Android ran it
  even for the item already selected, and an out-of-range index emptied the
  Win32 combo box. All five now agree, and the driver no longer compensates.
  `examples/picker` and its spec drive it on the native and the drawn surface.

- **A button's face can be any widget: `button_set_content`, and a button's
  block.** Whatever is declared in a button's block (`button("Raise") {
  canvas_create(24, 24) … }`) is its face in place of the caption, and the
  button stays a button: it clicks, takes the keyboard focus, and is named by
  its label (the label is still its text for the driver and its accessible
  name unless `a11y_label` gave it another). The face is click-through and
  out of the Tab order, and the button is as big as the face and its padding,
  not as big as the slack of its row. `button_set_content(button, face)` is
  the same by handle, for a face made outside the block, and replaces the
  private `aether_ui_widget_set_child_impl` extern the drawn controls and
  Voxael's toolbar reached for (`aether_ui_widget_set_child_impl` is now in
  the backend ABI header). GTK4, AppKit, Win32 and UIKit implement it; the
  Android backend's existing face mechanism takes it from a block as well.
  A face moved from another container (a canvas declared in a stack and given
  to a button) is no longer freed with its old parent on GTK4.
  `examples/button_content_demo`, and its spec proves the face is the button's
  child inside its box, the name and text are kept, the button clicks and
  takes focus.

- **A native view on AppKit (#193), and the driver reads what its engine
  shows.** `native_view` was Win32's alone. On AppKit it is now a
  layer-hosting NSView with a CAMetalLayer of its own, kept at the window's
  backing scale. `native_view_kind()` answers 2, and MoltenVK or Metal
  presents straight into it, with the toolkit's chrome over it. It realizes
  once the view is in a window with an area, headless included (the window
  is laid out but never shown, and MoltenVK still presents into the layer),
  and resizes on every change in pixels. `/widgets` types it `native_view`.
  The toolkit never sees those pixels, so `on_native_view_pixels(vid) |w, h|`
  lets the app hand them over: RGBA at the panel's size in pixels, read back
  from its engine. `/screenshot` on AppKit composites them where the panel
  lies, with what lies over it painted again, as it does for GPU views. A new
  `GET /nativeview/<id>/pixel?x=&y=` reads one pixel on any backend whose
  driver hooks report a native view's size (AppKit, Win32 and Android), and the spec
  client gains `native_view_pixel` and `native_view_size`.
  `examples/native_view_demo` gives a stand-in frame of one colour, and its
  spec reads it back. Low Water presents Ae3D's Vulkan renderer into one on
  the Mac (Ae3D #374, aether-lang-dev/ae3d#1364).

- **What a first-person game asks of a canvas: the secondary button held,
  pointer deltas, and pointer capture.** `canvas_on_right_press` and
  `canvas_on_right_release` hear the secondary button go down and come up
  (`canvas_on_right_click` fired on the press only, so "aim while held" could
  not be written). `canvas_on_pointer_delta |dx, dy|` gives the pointer's
  movement in points, which keeps coming at the screen's edge and while the
  pointer is captured. `canvas_capture_pointer(c, on)` holds the pointer
  for mouse-look and answers what the platform gave: 1 held (AppKit warps
  and disassociates the cursor; Win32 clips it; GTK4 on X11 warps it back to
  the centre; UIKit and Android use their pointer lock), 2 hidden only (GTK4
  on Wayland), 0 none (headless, no window on screen, or the window not
  key). Android grants it after the call returns, so there the call answers
  0 and `canvas_pointer_captured(c)` and `/widgets` (`pointer_captured`)
  turn 1 when the grant lands. Losing focus releases it everywhere. The
  driver gains `POST /canvas/<id>/rightpress`, `/rightrelease` and
  `/delta?dx=&dy=`, each through the platform's own events with `?real=1`
  on AppKit, Win32 and GTK4. The spec client `tests/lib/uidriver.ae` gains
  `right_press`, `right_release`, `pointer_delta`, `canvas_key_down`,
  `canvas_key_up` and `pointer_captured`. `examples/gameinput_demo` and its
  spec cover them (Phase 5e21a).

- **`datagrid_fit_height(g, px)`: the whole grid, header and horizontal
  scrollbar included, `px` tall.** `datagrid_set_height` sizes the rows
  alone, so a grid given its region's height came out a header and a
  scrollbar taller (341 for 300 on AppKit). On AppKit a window grows to fit
  what it holds and does not shrink back, so a grid built that way grew the
  window. After the grid's first layout the real header and scrollbar heights
  are used. Before it, the header's built height and an upper bound for a
  scrollbar are, so a grid sized as it is built never asks for more than
  `px`. In the Aether module, so the same on every backend. `datagrid_demo`'s
  spec checks the grid comes out at exactly 300, and fails with
  `datagrid_set_height` in its place (AppKit; GTK4 on cachyos).

- **`datagrid_on_double_click(g)` / `on_cell_double_click()`: a datagrid's
  double click, the app's to hear.** `|r, c|` as `on_click` gives them, a
  merge's top-left cell. A view-only grid did nothing with a double click and
  told the app nothing (the cell's double-click ran the edit-starter, which
  returned at once); an editable grid with the hook set gives the double click
  to the app instead of opening its editor (F2, Return and typing still do).
  In the Aether module, so on every backend. `examples/dblclick_demo` gains a
  view-only grid and `spec_dblclick_demo` a check, failing with the hook's
  call switched off (GTK4, cachyos).

- **`canvas_on_text(cv, cb)`: the text a user commits to a canvas, beside its
  keys (#214).** `cb(text)` gets each piece of committed text as the keyboard
  layout, a dead key or an input method makes it ("A", ",", "é", an IME's
  word); control characters (Return, Tab, BackSpace, Ctrl+letter) stay keys for
  `canvas_on_key`. Real on every backend: GTK4 a `GtkIMContext` (multicontext)
  fed the canvas's keys from a capture-phase controller, its `commit`; AppKit
  the canvas view as an `NSTextInputClient` (`keyDown:` hands the key to
  `interpretKeyEvents:`, the text arrives in `insertText:`, marked text held
  for dead keys and IMEs); Win32 `WM_CHAR`, surrogate pairs joined; UIKit the
  canvas a `UIKeyInput` while it has a text handler (presses passed on to the
  text system, the software keyboard's Return and delete reported as keys);
  Android the view a text editor to the input method (`commitText`) and a
  hardware key's character, dead keys composed. Driver: `POST
  /canvas/{id}/text?s=`, and `?real=1` on `/text`, `/key`, `/keyup` and
  `/scroll` sends the platform's own events where the backend can (Win32 posts
  `WM_KEYDOWN`/`WM_KEYUP` with the keyboard state set, so the loop and
  `TranslateMessage` make the text; AppKit a key event through the window).
  `examples/canvasinput_demo` + `tests/canvasinput_demo` (ci.sh, spec_matrix,
  the iOS simulator list). Verified with real keystrokes: xdotool into GTK4
  under Xvfb, `adb shell input text` on the Android emulator.

- **`min_width(px)`, `min_height(px)`, `onsecondaryclick()` and `detach(h)` as
  block words.** The floors and the right click were explicit-handle verbs
  only (`set_min_width(h, px)`, `on_secondary_click(h, cb)`), so a widget's
  own block could not say them: `button("Expert") { min_width(125);
  min_height(35); onsecondaryclick() callback |x: float, y: float| { ... } }`
  now does. `detach(h)` takes a widget out of whatever holds it, the parent
  found for you (`remove_child` wants both). Pure DSL over the existing
  backend calls, so every backend has them. Wanted by ChrysaLisp's Minefield
  translated to aether-ui (`:min_width`, a right click, `(. view :sub)`).
  `tests/min_size` checks the floors from a block and `detach`.

- **`POST /focus/move?dir=forward|backward`: the driver moves the keyboard
  focus as Tab and Shift+Tab do, and says where it went.** The answer is
  `{"moved": bool, "handle": N, "type": "...", "widget": {as /widget/N}}`, so a
  spec asserts the ORDER a person's Tab walks (not only that something has
  focus). The move is the toolkit's own focus order and nothing else: no app
  key handler hears it first (`/window/key?combo=Tab` goes by them, and a grid
  that takes Tab for its cursor hid the order). It wraps at either end. Real on
  every backend: GTK4 `gtk_widget_child_focus` (focus cleared and tried again to
  wrap), AppKit and UIKit a depth-first walk of the view tree for the views that
  take focus (AppKit's own key-view loop depends on a system setting; the
  registry's order is the order widgets were MADE, so a panel built later came
  last whatever it sat beside), Win32 the window tree from the top of the Z
  order (WS_TABSTOP, shown, enabled), Android `View.focusSearch` with the
  window's content taking it at the end when nothing has it. `uidriver.ae`:
  `focus_move`, `focus_next`, `focus_prev`, `focus_move_body`. sae passes the
  route on its control bus; `examples/focus_order_demo` +
  `tests/focus_order_demo`. Also: `aeui_accel_text` is `static inline`, which
  the Android backend's `-Wall -Werror` compile of the header refused.

- **`reorderable(stack, cb)`: a stack's children dragged among themselves.**
  The children of an hstack or vstack can be dragged to reorder (a
  spreadsheet's sheet tabs); a bar shows the gap a dragged child would land
  in, and `cb(from, to)` runs with the child's index and the index it would
  have after the move. The toolkit moves nothing: the app rebuilds the row
  from its own state. Real on every backend: GTK4 `GtkDragSource` +
  `GtkDropTargetAsync` on the stack over a private mime type; AppKit an
  `NSDraggingSession` from a pan recogniser that delays the press (a click
  still clicks); Win32 a `WH_MOUSE` thread hook that takes the capture from
  the child past the drag threshold; UIKit `UIDragInteraction` +
  `UIDropInteraction`; Android `startDragAndDrop` from a long press. The
  driver's `POST /widget/{child}/drag` plays the gesture through the stack's
  gap rule, `/widget/{stack}` reports `"reorderable": true`.
  `tests/reorderable` (headless: the gap-to-index rule),
  `examples/reorderable_demo` + `tests/reorderable_demo` (over the driver,
  with the row's real geometry). Answers the spreadsheet's
  `asks/aether-ui-drag-to-reorder.md`.

- **A headless clipboard.** Under `AETHER_UI_HEADLESS` every backend's
  `clipboard_write` and `clipboard_read` use an in-process buffer, never the
  system's, and the driver reads and sets it: `GET /clipboard`, `POST
  /clipboard?text=T` (uidriver's `clipboard()` and `set_clipboard(text)`).
  A spec that copies no longer overwrites the clipboard of the machine it
  runs on. `AETHER_UI_TEST_CLIPBOARD=1` does the same with real windows (for
  a spec that also measures them: GTK lays nothing out headless).
  `tests/clipboard/spec_clipboard.ae`, run headless by ci.sh.

- **Ctrl+arrows in `datagrid`: to the edge of the data**, as a
  spreadsheet's: from a cell showing something whose neighbour does too,
  to the last such cell of the run; otherwise to the next cell that shows
  something, or the grid's edge. Ctrl+Shift extends the selection. Hidden
  rows and columns are stepped over, and going left the frozen leading
  columns are not data (the first column that scrolls is the edge). Shared
  Aether code, so every backend has it.

- **`datagrid_fit_col(g, c)`**, and a double click on a header's grip: a
  column as wide as its header and the cells on screen, each measured in
  its own label's font, plus room; clamped, and told to `on_col_resize`.
- **`text_measure(label, text)`**: how wide `text` would be in a label's
  font (GTK4 a Pango layout from the label, AppKit and UIKit
  sizeWithAttributes, Win32 GetTextExtentPoint32 with its font, Android its
  Paint's measureText).
- **`datagrid` cell styles and editor starting text.** `cell_style()`
  (`datagrid_cell_style`) styles a cell from the model as AeCS properties:
  `"background: #ffe0e0; color: #b00000; font-weight: bold; text-align:
  end"`, re-applied to a widget only when its string changes. `edit_text()`
  (`datagrid_edit_text`) is what an editor opened by F2, a double click or
  Return starts with: a spreadsheet shows `234` and edits `=200+34`. The
  selection range is now blended half and half over a cell's own
  background, and the cursor is a 2px `#2f6fd0` border over the range
  colour (it was a darker fill, which hid a styled cell).
- **`on_focus_change(widget) |inside|`** and its ambient form
  `onfocuschange()`: keyboard focus came into a widget or anything inside
  it, or left. Focus leaving the application is not a change. GTK4 the
  window's focus-widget, AppKit the window's first responder (KVO), Win32
  the focused window after each message and focus(), UIKit text editing
  begin/end, Android the view tree's global focus listener. `datagrid`
  commits an open editor when focus leaves the grid.
- **`key_text(name)`**: the text a key name types (`"comma"` is `","`,
  `"KP_7"` is `"7"`, `"Left"` is `""`). `datagrid` opens an editor for any
  key that types something, punctuation included.
- **`pointer_cursor(widget, name)`** and its ambient form
  `pointer_shape(name)`: the mouse pointer's shape over a widget
  ("col-resize", "row-resize", "move", "grab", "pointer", "text",
  "crosshair", "not-allowed", "wait", "default"). GTK4
  `gtk_widget_set_cursor_from_name` (the driver reads GTK's cursor back),
  AppKit a cursor-update tracking area, Win32 `WM_SETCURSOR` (a label's
  through the window that gets its mouse), Android `View.setPointerIcon`,
  iPadOS a `UIPointerInteraction` (resize arrows as pointer accessories).
  The driver reports it as `cursor`. `datagrid`'s resize zone is now a 6px
  grip at each header cell's right edge with the col-resize pointer; a drag
  on it resizes, a drag on the label moves the column.
- **Accessible grids** (docs/design/data-grid.md, phase 5):
  `a11y_grid`, `a11y_grid_row`, `a11y_grid_cell`, `a11y_grid_header` and
  `a11y_next_role`, real on every backend (GTK4 relations and construction
  roles, AppKit index ranges and header elements, UIKit data-table
  protocols, Android CollectionInfo, a Win32 UI Automation provider with the
  Grid/Table/GridItem/TableItem patterns). `datagrid` uses them: a screen
  reader hears the row and column a cell shows and its column's header, and
  they follow the scroll. The driver reports `a11y_rows`/`a11y_cols`/
  `a11y_row`/`a11y_col`/`a11y_header`, read from the platform on GTK4,
  macOS and Android. `spec_datagrid_demo`: 32/32 on macOS, GTK 4.6 and
  4.22, win11, FreeBSD and Android; the Win32 provider checked once with
  PowerShell's UIAutomationClient on the interactive desktop.
- **`datagrid` editing** (docs/design/data-grid.md, phase 4).
  `datagrid_on_edit(g) |r, c, text|` makes a grid editable: F2, a double
  click, Return (with no on_activate) or typing opens a text field over the
  cell with the caret at the end; Return commits and moves down, Tab right
  (Shift+Tab left), Escape cancels, a click elsewhere commits.
  `datagrid_edit`, `datagrid_edit_commit`, `datagrid_edit_cancel`,
  `datagrid_editor`. `spec_datagrid_demo`: 28/28 on macOS, the iOS
  simulator, GTK 4.6 and 4.22, win11, FreeBSD and Android.
- **`textfield_select(field, start, end)`**: select a range of a text field,
  or place the caret (start == end; -1 is the end), on every backend; the
  driver reports a field's selection as `sel_start` / `sel_end`.
- **`on_drag(widget) callback |phase, x, y|`**: a press, drag and release on
  any widget (a label, a stack, a control). Phase 0 is the press at (x, y)
  inside the widget; phases 1 and 2 (move, release) give the offset from the
  press, which stays right when the widget resizes or moves under the
  pointer. GTK4 `GtkGestureDrag`, AppKit and UIKit pan recognisers, Win32 a
  captured press (through the parent for a label), Android the view's touch
  stream; the driver's `POST /widget/{id}/drag?x=&y=&dx=&dy=` replays one.
- **`datagrid` column resize and reorder** (docs/design/data-grid.md,
  phase 3). Drag a header cell's right edge (6px) to resize its column
  live, clamped (24-1000 by default, `datagrid_col_limits`); drag a
  scrolling column's header elsewhere to move it. A view-to-model column
  map with per-column widths that travel with a moved column;
  `datagrid_col_width`, `datagrid_set_col_width`, `datagrid_move_col`,
  `datagrid_col_model`, `datagrid_on_col_resize`, `datagrid_on_col_move`.
  `spec_datagrid_demo`: 21/21 on macOS, the iOS simulator, GTK 4.6 and
  4.22, win11, FreeBSD and Android.
- **`datagrid` selection and keys** (docs/design/data-grid.md, phase 2):
  one rectangle from an anchor to a cursor cell. A click selects (and focuses
  the grid, one tab stop), Shift+click extends; arrows, Shift+arrows,
  Home/End (Ctrl: the grid's corners), Page_Up/Page_Down, Ctrl/Cmd+A and
  Return; the cursor scrolls into view and the cells are painted for the
  selection. `datagrid_select`, `datagrid_select_range`, `datagrid_on_select`,
  `datagrid_on_activate`, `datagrid_cursor_row/col`,
  `datagrid_anchor_row/col`, `datagrid_is_selected`. `spec_datagrid_demo`:
  16/16 on macOS, the iOS simulator, GTK 4.6 and 4.22, win11, FreeBSD and
  Android.
- **`datagrid_on_click(g) callback |r, c|`**: a click on a cell, with the
  row and column it shows at the moment of the click (scrolling moves what
  a cell widget shows). `spec_datagrid_demo` clicks before and after
  scrolling: 8/8 on macOS, win11, the Android emulator, GTK 4.6, GTK 4.22
  and FreeBSD.
- **`datagrid`: a virtualised grid** (docs/design/data-grid.md, phase 1).
  `datagrid(rows, cols, vis_rows, vis_cols, frozen) callback |r, c| { ... }`
  takes its cells from a function, so a 100,000 x 50 model costs nothing
  until shown; only vis_rows x (frozen + vis_cols) cell widgets exist, made
  once, and scrolling rewrites their text. The header row
  (`datagrid_header`) and the frozen leading columns are not in what
  scrolls, so they stay put. Its scrollbars are native sliders (a `vslider`
  beside the body, a `slider` under it); `datagrid_scroll_to` moves it from
  code. Composed in Aether, so the same on every backend.
  `examples/datagrid_demo` + spec (ci.sh Phase 5e9g, the iOS simulator
  phase, the spec matrix): 148 widgets for 5,000,000 cells, before and
  after scrolling to row 90,000 and column 40; the header stays on top and
  the row numbers stay at the left. 6/6 on macOS, win11, the Android
  emulator, GTK 4.6 and GTK 4.22.
- **`vslider(min, max, initial, cb)`: a vertical slider**, minimum at the
  top and values increasing downward (a scrollbar's direction) on every
  backend: GtkScale turned vertical, NSSlider vertical with its value
  mirrored (its minimum is at the bottom), a TBS_VERT trackbar, a UISlider
  turned a quarter turn in a box that takes the layout's size (Auto Layout
  sizes the unrotated bounds), and Android's AetherVSeekBar (a SeekBar
  measured, drawn and touched a quarter turn round).
- **Driver `GET /canvas/{id}/nodes`: a vg scene's content as data.** After
  each flush, while the driver runs, vg publishes the scene's nodes in draw
  order: kind (circle, rect, line, path, text, image), visibility, canvas-px
  bounds as hit-testing has them, fill, stroke and a text's text; the route
  returns the latest (404 for a canvas that is not a vg scene). A spec reads
  a scene back instead of sampling pixels or clicking cells (Flutter's
  finders, AssertJ for Swing). Shared server, so every backend; the JSON is
  built only while a server runs, and a release build's no-op control never
  builds it. `spec_vgpaint_demo` reads scene 6's two nodes on macOS, win11,
  Android and both GTKs.
- **A vg text has bounds**: canvas px, from the anchor through the scene and
  its transform, the toolkit's own width for its size and the font's
  ascent and line height. Text could not be hit-tested or reported before.
- **`on_submit(field, cb)`: Return in a text or secure field** (Swing's
  ActionListener, QML's onAccepted), cb(text), on every backend: GtkEntry
  and GtkPasswordEntry's `activate`, NSTextField's action, Win32's message
  loop catching Return before the dialog manager turns it into the default
  button, UIKit's EditingDidEndOnExit, Android's editor action (the
  keyboard's Done, or Enter). The driver's `POST /widget/{id}/submit` takes
  each platform's own path; `examples/submit_demo` and its spec (ci.sh Phase
  5e9f, the iOS simulator phase, the spec matrix).
- **vg `text_set_pos(node, x, y)`**: a text moves after it was made, as a rect
  does by its x/y (sae's `vg.set` on a text). Its position is in the
  element's geo0/geo1 from the start, for readers.
- **`docs/design/data-grid.md`**: a design note for a real data grid
  (virtualised cells, column resize and reorder, cell selection, editors, a
  sticky header, grid accessibility), from a survey of what `table`,
  `listbox` and `vlist` already have.
- **`image_rendering("pixelated")` in vg, and `canvas_image_smoothing` in
  ui, on every backend.** An image or raster scaled up draws each source
  pixel as a crisp square instead of smoothing between them: a Life board,
  pixel art, a heat map's cells (CSS's and SVG's `image-rendering`;
  `crisp-edges` and `optimizeSpeed` read as pixelated). The canvas call is
  the web canvas's `imageSmoothingEnabled`: recorded into the command buffer
  as state, it holds for the image blits after it, and vg switches it off
  for one blit. GTK4 samples with `CAIRO_FILTER_NEAREST`, AppKit and UIKit
  with `kCGInterpolationNone`, Android clears the Paint's FILTER_BITMAP
  (explicitly: since Android 9 a Paint constructor ORs it back in), and
  Win32 uses nearest when shrinking too (it already enlarges unsmoothed;
  README). A partial replay looks back for the state in force where it
  starts. `examples/pixelated_demo` and its spec (ci.sh Phase 5e9e, the
  iOS simulator phase, the spec matrix) read a 2x1 buffer scaled across
  200 units back as pixels: pure red ten units from the cells' boundary.

### Changed

- **A moving scene costs less where it stands still** (ae2d). A circle,
  rectangle, line or path that is as it was at the last frame is not styled,
  measured or written out again, whether `vg.kept` made it or the scene is
  simply painted again; and a canvas reads a colour once, not once for each of
  its four parts. Nothing to change in an app. From a port of Moi's Daybreak.
- **AeVG is in the ae2d package now, and needs no toolkit.** `vg` moved to
  `deps/ae2d/vg` with its history, so that Ae3D, a server or a test can draw
  with it and link nothing of aether-ui. An app's source is as it was
  (`import vg`, `import vg.live`); its build must have both folders on the
  module path, `--lib <aether-ui> --lib <aether-ui>/deps/ae2d`, which any app
  that shows a vg scene already has. A symlink to aether-ui's `vg` folder no
  longer finds all of it. What stays here is what needs a window: `vg.live`,
  `vg.backend.canvas`, `vg.chart`. New with it: `into(off, scene)` in
  `vg.offscreen` puts a surface's drawing in an ae2d scene of the program's.
- **`vgcore/` is now `ae2d`, a package of its own** (`aether-lang-dev/ae2d`),
  here as the git submodule `deps/ae2d`: the modules are `ae2d.scene`,
  `ae2d.draw`, `ae2d.gpu` and the rest, with their history. It is a separate
  repository so that a 3D engine can draw the same scenes without depending
  on this toolkit, and this toolkit never depends on an engine.
  **What a project built on aether-ui does:** `git submodule update --init`
  in its aether-ui checkout, and add ae2d's root to the module path wherever
  it gives aether-ui's: `--lib <aether-ui> --lib <aether-ui>/deps/ae2d`, or in
  its own `aether.toml` `[dependencies]` and `[patch]` as aether-ui's has
  them (a dependency's manifest does not reach its consumer, aether#2335).
  `build.sh` adds it itself. Anything that imported `vgcore.x` imports
  `ae2d.x`; there is no forwarding module.
- **`vg/backend/gtk.ae` is `vg/backend/canvas.ae`** (`canvas_backend_new`,
  `canvas_backend_canvas_id`, `canvas_backend_redraw`). It was never GTK's
  alone: it is the one adapter from vg to aether-ui's canvas, which each
  platform's backend implements with its own 2D drawing (Cairo, Core
  Graphics, GDI+, Android's canvas). `vg/backend/gtk.ae` stays, as the old
  three names forwarding to the new, so code that imports it still builds.

- **`weight(n)`, `width(px)` and `height(px)` are in-block words; by handle
  they are `style_weight`, `style_width` and `style_height`.** Inside a
  block they act on the element the block is of, as `bg_color`, `font_size`
  and `min_width` do, so a layout is sized where it is written:
  `vstack(4) { width(140); weight(1); ... }`. This follows the toolkit's
  rule that the bare noun is the in-block word and `style_` takes a handle.
  Every caller in this repo moved, and so did sae, OpenDisk-ae and
  fight-flash-fraud-port. A stale `width(h, 100)` does not compile: a handle
  is not a block's context. `set_width` and `set_height` (exact pins) are
  unchanged. `fillacross_demo` and `barfill_demo` now use the in-block
  forms, and their specs fail when the words are made to do nothing.

- **The driver answers no 5xx for things that are not server failures.** A
  5xx says the server broke; these were the app answering honestly that it
  could not.
  - A route that is not wired on a backend answers **404** (it was 501), and
    `spec_route_parity` now counts it as the parity gap it is.
  - `POST /window/resize` on iOS, whose window the system sizes, answers
    **409** with the size the window has (`{"w":..,"h":..}`). It used to
    answer 200 without resizing. With no window it answers 404 on every
    backend.
  - `POST /menu/{id}/native_activate` on iOS, which has no menu bar, answers
    409 "no menu bar on this platform".
  - `uidriver.resize_window` and `drag_window` return 1 when the window took
    the size and 0 where the platform sizes it. `spec_fillacross_demo` and
    `spec_splithold_demo` use that instead of probing the root widget's width.
  - `uidriver.menu_native_activate` returns -1 where the platform has no menu
    bar.
  - `uidriver.post_answer` is new: a POST's status and body.
  - The three 5xx answers left are real failures: out of memory, and a
    screenshot capture that failed.
  - A new result code, 4 (conflict), lets a backend say the platform rules
    an action out.

- **BREAKING: widget handles are `ui.Widget`, a distinct type, not `int`.**
  `type Widget = distinct int`: every builder returns one, every handle-form
  verb (`set_text`, `style_*`, `width`, `on_click`, `remove_child`, ...) takes
  one, and the toolkit's own callbacks hand one over (`each`/`vlist`'s
  `parent`, `listbox`'s `row`, `col_delegate`'s `cell`, `disclosure`'s body).
  Callers change: a local, field or parameter holding a handle is `Widget`,
  not `int`; "no widget" is `NO_WIDGET` (`const NO_WIDGET = 0 as Widget`,
  which needs Aether 0.974.0), not `0` (a local that starts as `0` and later
  gets a widget must start as `NO_WIDGET`, as must `apply_styles(NO_WIDGET,
  s)`); `w as int` where a handle goes into an int
  array, a C call of the app's own, or an explicit parent (`text(row as int,
  "x")`, the builder's `_ctx: ptr` slot); `n as Widget` back out of an int
  array. Canvas, gpu and native-view ids, state handles, windows, overlays,
  sheets, menus, timers and trays are separate id spaces and stay `int`. No
  int overloads are kept. Why: inside a builder block `bg_color` is the
  ambient setter (`_ctx` injected, then r, g, b, a), and an app that wrote
  `bg_color(nav, 0.2, 0.3, 0.4)` (meaning `style_bg_color(nav, ...)`)
  compiled, the int handle converted into the float `r`, and painted the
  wrong widget the wrong colour. It is now E0200, and `ci.sh` Phase 0c keeps
  it so (`tests/compile_fail/bg_color_handle.ae` must be refused). The C ABI
  is unchanged: `Widget` lowers to a C `int`, and the module's externs carry
  it in their signatures. Every example, app and headless test updated.

- **`tests/cssbatch_demo` holds a restyle to its sheet loads, not to a time.**
  The spec asserted that a 500-label restyle reached the next timer tick
  within 100 ms; on a busy ae-x64 it took 40 to 220 ms while the batching
  worked (64 sheet loads, 20 to 70 ms of GTK parsing there, plus waits for the
  CPU), and ~18 ms idle on cachyos. The GTK4 backend now counts loads of its
  style-rule sheets and the driver reports them (`GET /style_loads` ->
  `{"loads":N}`; AppKit, Win32, UIKit and Android have no sheets and report
  0), and each round is held to 1 to 64 loads, where a reload per rule was
  3,000. The times are still reported.

- **`datagrid` is written declaratively.** `datagrid(rows, cols, vis_rows,
  vis_cols, frozen) { ... }`: the grid is the receiver of its block, as a
  button is of its own, with verbs `cells()`, `headers()`, `column_width()`,
  `column_limits()`, `on_cell_click()`, `on_cell_select()`,
  `on_cell_activate()`, `on_cell_edit()`, `on_col_resize()` and
  `on_col_move()`. The cell function moved from datagrid's trailing
  callback into `cells()` (or `datagrid_cells(g, fn)`). Every
  `datagrid_*` setter and registration now returns the grid, so they chain
  (`g.datagrid_col_limits(24, 400).datagrid_on_select() callback { ... }`);
  `on_submit` and `textfield_select` return their field. `on_edit` is
  given the MODEL column, as the cell function is. New ambient forms
  `ondrag()` and `onsubmit()` for a widget's own block; a field that takes a
  block is `textfield_bound`. docs/guide/dsl-with-scope.md shows the forms.
- **Aether floor 0.801.0, aeb v0.326** (CI `AETHER_REF`/`AEB_REF`,
  `bootstrap.sh` `MIN_AE`). A real floor: 0.796.0-0.800.x crash vg click
  handlers that capture (aether #2670/#2671 defeated the `kept = h` alias
  workaround); 0.801.0's #2703 boxes a retained closure into a `ptr` field.
  vg's setters (`vg/grammar/element.ae`, `events.ae`, `bind.ae`,
  `vg/module.ae`, `vg/region.ae`) store directly again; the 23 aliases are
  gone and `asks/aether-closure-drain-through-fn-store.md` is RESOLVED.

### Fixed

- **GTK4: `image_fill` on a picture already shown is drawn** at once. GTK
  refused to be told of the change, with a `gdk_paintable_invalidate_contents`
  line in the log for each picture. Reported by Grove.
- **A tab on GTK4 is as wide as its title**, not 130 or so whatever it says:
  five short ones took 650. They still share the width they are given.
- **Win32: an overlay keeps a width or a height it was given**, where it was
  never under 40 by 24, and an empty one took no notice of it at all. And
  `on_focus_change` hears at once when the driver moves the focus on.
- **macOS and Win32: `focus(h)` and the driver's `/widget/{id}/focus` give a `richtext`
  the keyboard**, as a click does. They did nothing. Found by Grove.
- **GTK4: wrapped text in a row is as tall as its lines.** It was measured at
  one letter a line: a long list item, or a piece of code in `ui.markdown`, left
  an empty space a screen high.
- **Android: a long list item in `ui.markdown` is not cut short.**
- **Win32: a `richtext`'s words are written once**, when it is laid out, and not
  again for every span; and under Wine it has its height.
- GTK4: the first `/screenshot` of a hidden window (`AETHER_UI_HEADLESS=1`) is of
  all of it. Asked for as the app started, on a busy machine, it could be blank
  or an error. Found by Grove.
- A shape cut by `clip_rect` or `clip_path` lost a little memory each time it
  was painted, and had its outline searched for a box that only a clip in units
  of it asks for (ae2d).
- GTK4: a scroll bar with nothing to scroll draws nothing, and keeps its room.
  Its track was a solid band from end to end, which a datagrid showed twice when
  all its rows and columns fit. Found by Grove.
- **An SVG drawn by AeVG is nearer to a browser's** (ae2d). A gradient is turned,
  mirrored and slanted with the shape it paints, lies right in a box that is not
  square, and takes `opacity`, `fill-opacity` and `stroke-opacity`; of several
  stops at one offset the last is what comes after it. `mix-blend-mode` is
  drawn, `currentColor` is the `color` where it is, and a path that goes on
  after a `Z` with no `M` begins where the closed part did. A gradient has what
  it does not say itself from the one it refers to: units, transform, spread and
  coordinates, and not its stops alone. From RexxAE's list.
- **An italic the family has no face for leans**, where vg draws the letters
  itself; it was upright.
- **A wide blur no longer costs more than a narrow one.** An 800-pixel logo with
  two soft shadows took 2.2 seconds and takes 0.3.
- Win32: a pop-up's card is measured as it is laid out. Each row nested in it
  added 16 px and a width it was given was passed over, so a card of many rows
  opened as wide as the window. The outline of a container with round corners
  follows them, where it was cut off at each.
- GTK4: a pop-up opened beside a widget is placed by its size with its padding
  and its outline, which were not counted when they had just been set.
- macOS: with `window_titlebar_buttons(win, 0)` a press where the system's
  buttons had been did not move the window. Found by moi's Sona.
- **GTK4: `on_layout` left a stack's border out** of the size it gave, which
  `widget_rect` and the other platforms count: 4 points with a border of 2.
- **GTK4: `zstack_place` on the first child** of a `zstack` placed nothing: the
  child filled the stack instead.
- **Text on a canvas that its font has not got.** On Linux Japanese, Hebrew,
  Thai or an emoji in a `text()` was a row of boxes whatever fonts the machine
  had, and Arabic came out in separate letters: such a run is Pango's now. On
  Windows emoji were boxes: they are Segoe UI Emoji's, in the text's colour.
- **`alignment(h, n)` does something on Windows, and on Linux reaches the
  children added after it.** 10 puts a row's children in its middle, 9 a
  column's, on every backend, and a button in a tall row is no longer pulled to
  the row's height on macOS.
- **The driver took the window's frame off its size at every read**, on X11
  with no compositor, for a window that draws its own frame.
- **A text with `fill("none")` was filled black**; it is its outline alone.
- **A loaded SVG's group opacity was put on each of its shapes**, so that one
  showed through another; and a `<use>` of itself crashed.
- **`on_drag` hears a press that does not move on macOS and iOS.** It was told
  nothing until the pointer had gone 3 points (10 on iOS), so a click on a
  button or a tab drawn by the app, heard through `on_drag`, did nothing. Now
  a 0 as it lands and a 2 as it is let go, as on the other platforms; a click
  on the same widget is still a click. Found by the Schevana port.
- **A key typed at a sheet stays with it in a hidden window on Windows.** The
  focus was left in the window behind, so what goes by the focus, a grid's keys
  among it, still heard it there. Only tests saw it. Found by Grove.
- **`bind_text` and `bind_stroke` in vg work on a shape that has no other
  binding or handler**: it was never asked again, so the words stood still.
- macOS: an app with an "Edit" menu of its own has Command-C, -V, -X, -A and -Z
  in its text fields again. That menu took the standard one's place, keys and
  all, also when it had no Copy.
- **A canvas that moves is no longer painted anew for it on GTK4**, 4.14 and
  later. GTK's GPU renderers drew a canvas on the CPU and sent it up again on
  every frame that touched it, also where it had only moved or something over
  it had. It is now given to them as a texture, kept until the canvas is
  painted again. Found and first patched by Schevana.
- **A canvas is sharp on a scaled screen on GTK4.** It was painted at its size
  in units and blown up.
- **A widget that moves as it is dragged keeps up with the pointer on GTK4.**
  `on_drag` gave the offset in the widget's own coordinates, which move with
  it, so it stuttered and went about half as far. The offset is now the
  pointer's, as it was on the other backends. On iOS the offset now counts
  from the press; it left out the first ten points or so. Found, with the fix, by
  Schevana. `examples/touch_demo` has a box to drag, and CI drags it with a
  real finger and a real mouse.
- **A grid's cell icons change about twice as fast on Windows**: 54 ms for a
  screenful of 32 mixed ones where it was 106, on the lab machine. A cell keeps
  its icon's window shape when the next icon has the same one, and the old
  picture is not taken out before the new one goes in. Then again: cells that
  show the same icon share its picture, a hidden window is not told to paint,
  and a label given the text it has is left alone. The same jump, 160 cells:
  29 ms from 62 in a hidden window, 209 from 248 on screen, painting included.
  Asked for by Grove.
- **A canvas that is taken away gives its memory back**, on every backend. Its
  commands and their images, the picture kept for reading pixels, its painted
  surface (GTK4, Android) and its input method (GTK4) were kept for as long as
  the program ran, on GTK4 2.4 MB for one of 800 by 600, so an app that opens
  and closes windows of its own grew with each. A call with the id of a canvas
  that is gone does nothing, as with any id that is none.
  `examples/canvasgone_demo`. Found, and mended on GTK4, by Schevana.
- **A press on a canvas stays the canvas's on Windows**: a drag that left it
  lost its moves and its release, where GTK4 and AppKit keep both.
- **`widget_rect` of a child just placed in a zstack is right at once on
  macOS**, not only after the next layout.
- **A raised panel stays raised on Windows.** Any later layout, moving the
  panel among them, put a zstack's children back in the order they were made.
- **A native view realizes on Windows when it is laid out at just the size asked
  for.** `on_native_view_realize` never fired then.
- **A macOS screenshot stacks overlapping engine views as the screen does**: it
  painted them in the order they were made, not from the back.
- **The Android backend compiles again**: a method was declared
  twice in it.
- **A canvas that has not been painted has its size for the driver on GTK4 and
  AppKit too.** `/canvas/{id}/debug` said 0 x 0, so in a headless sheet on GTK4,
  which is never painted, `/canvas/{id}/pixel` needed `w` and `h`. The area
  stays 0 until there is a paint. Found by Grove.
- **`build.sh` links SQLite, FFmpeg and OpenGL for a program that reaches them
  through a module of its own**, in another directory or behind a link. It
  looked for the import in the program's directory, and now asks the C it has
  just made. Found by the moi ports.
- **A textarea can be lower than 80** on GTK4 and AppKit. The 80 it opens at
  was a floor as well, so `set_height(area, 55)` left it 80 high, over what was
  under it; on GTK4 its scrollbar was a second floor, of 46. A height it is
  given is now its height. Win32 had it right. GTK4's from the Slint ports;
  `pinsize_demo` and its spec show it.
- **The driver's JSON stays JSON when a long text is not ASCII.** A widget's
  text, accessible name and placeholder, an announcement and a string state are
  each copied into a buffer, and a copy that ended inside a UTF-8 character went
  out as it was: `/widgets` was then no JSON, and a spec found no widget at all.
  The cut character is left out. From Schevana, whose REPL prompts with a λ;
  `textarea_demo` and its spec show it.
- **Win32, touch mode: a window grows taller as well as wider** for controls
  that touch mode made bigger; tabs asked for no height of their own.
- **Win32: no stray marks left under a styled button** that has moved or
  shrunk; its face was drawn a pixel short on the right and at the bottom.
- **`/widget/N/drag` keeps the fractions of dx and dy**, on every backend.
- **GTK4: Escape closes an open menu first**, and the overlay it was popped
  over only with the next one, when the key comes from the driver.
- **GTK4: `/screenshot` of a window that is not on a screen
  (`AETHER_UI_HEADLESS`) has its menu bar and all of its content**; there was
  a blank strip as high as the bar, and as much missing at the bottom.
- **macOS: a driven drag lays the window out first**, so one that follows a
  rebuild at once finds the new children where they will be.

- **AeVG's own renderer draws Courier, Helvetica and Times in the faces Linux
  has for them**, URW's Nimbus, as every other program there does; it took
  heavier stand-ins. They are `.otf` files, which Aether 0.1035.0 does not
  read yet: until one does, the stand-ins stay.
- `svg-compare-aevg.py` knows where librsvg's picture is not the measure: three
  drawings that give no frame are given one, a text of no family is "serif" in
  both, and one W3C test librsvg fails is scored against Firefox.
- **The SVG converter keeps `fill-rule`**, so a converted drawing keeps its
  holes: from a shape, its inline style, a group or the root `<svg>`. In vg it
  is a new word, `fill_rule("evenodd")`, on a shape or on a `g()` for all in it.
  The editable form also carries the root's own fill and stroke now, and imports
  `transform`, `text_sized` and `text_anchored`: a drawing that used one of
  those did not compile. The headless form compiles again too, and
  `svg-compare-aevg.py --transpile` with it.
- **AeVG's text is measured in the face it is drawn in.** Text anchored in the
  middle or at its end, `vg.text_width`, `text_extent`'s width, `ellipsize` and
  a text's bounds used the toolkit's default face, while the text was drawn in
  its own family (or a serif face, with none named), so labels stood off centre
  and fitted ones could overrun. The backends have a new function for it,
  `aether_ui_canvas_text_width_impl(size, text, flags, family)`: a program that
  links stubs of the metrics instead of a backend needs one of it too. **This
  moves labels** that a program draws with `ui.canvas_fill_text` and places by
  `vg.text_width`: that text is sans-serif when no family is named, vg's serif.
  Measure it with `ui.canvas_text_width`. The
  driver's `GET /text_extent` takes `family=`.
- **Trajan's Column has its shading.** 28 blocks were black, their gradients
  never having been brought over, and the opening in the drum's top was filled.
  The file now says whose drawing it is (Hk kng, Wikimedia Commons) and that it
  is under CC BY-SA 3.0, not aether-ui's own licence.
- **`on_frame` no longer runs twice in a row after the app pauses.** With the
  app's own thread busy for over 100 ms, the timer that stands in for a stopped
  display took the display for stopped and delivered a frame, and the display's
  own came 0 ms after it. It now waits to see whether the display's comes.
- **Win32: room asked for in a split pane is lent, not taken.** A widget asked
  to be bigger than its pane moved the divider for good, and took the room
  from the other pane even where something was pinned there: Vaector's 640
  canvas was drawn at 632, so its drags landed 1.2% off. The window now grows
  instead, and once the widget stops asking the divider goes back to where the
  app or the person put it. (`examples/splitask_demo`.)
- **AppKit: a label with `text_truncate` no longer widens the window.** Its
  whole text was the least the window could be: a status line with a long
  path took a 964 px window to 2391.
- **A `g()` in a live `vg` scene hands its fill, stroke, linecap, linejoin,
  dash, class and `transform` on to the shapes inside it, and its
  `visible_when` shows or hides them all**, clicks included. All of these did
  nothing on a group, so a transpiled drawing whose `<g>` moves or paints its
  children came out in the wrong place or black: Trajan's Column drew an empty
  window. A group's `clip_path` is now in the group's own space, as SVG has it.
- **AppKit: many sizes set inside a split pane no longer freeze the app.**
  Each `set_width` or `set_height` in a pane, with the window up, measured
  both whole panes and laid the window out, so a page of n sized rows cost n
  solves of n rows (a long Markdown page in Grove: over half an hour). The
  split view's floor is now worked out once a turn of the run loop, only for
  a size across the divider, only when the size changed, and not for what is
  inside a scroll view. (Since 155d688f; found by Grove.)
- **Win32: what is pinned in a split pane no longer stops the divider.** A
  pane was held to the natural width of its content as soon as anything in it
  had a width, and a grid gives its cells the width the pane has. A widget
  asked to be bigger than its pane still gets its room (the divider gives
  way, then the window grows), once, as it is asked; it is no floor after.
  (Since 6144b139; found by Grove.) `examples/splitpins_demo` holds both.
- **Win32: an item chosen from a popped menu runs.** `menu_popup` and
  `menu_popup_at` gave the menu the anchor's parent, a stack, as its owner,
  and a stack's window procedure takes `WM_COMMAND` for its child controls'
  notifications alone: the menu showed, an item was clicked, the menu closed
  and nothing ran, while the same item in the menu bar did. The owner is the
  top-level window and the chosen item comes back from `TrackPopupMenu`
  itself. (Found by hand on RexxAE's Vaector.)
- **The driver: a click whose handler pops a menu is answered (AppKit,
  Win32).** There, a menu popped while the driver runs one of its actions is
  recorded (`GET /popup`) and not shown; GTK4's popups do not block, and it
  still shows them. That was so for a secondary click only: a
  plain click on a button that opens a menu showed it, and AppKit's and
  Win32's popups run a loop of their own, so that reply and every request
  after it waited for a person to close a menu.
- **GTK4: a menu bar first attached with the window already up is drawn.**
  A GtkApplicationWindow takes the application's menubar when it is realized
  and not again, so `attach_menu_bar(0, bar)` on a showing window that had
  none put the bar in the model and nothing on the screen, and
  `menu_bar_shown` said it was there. The window is now made to take it, and
  `menu_bar_shown` reads the bar the window draws.
  `tests/command_demo/late_bar.py`. (Found by hand on RexxAE's Vaector.)
- **Win32: the native file, folder and alert dialogs belong to the app's
  window.** They had no owner, so they were not modal: the window behind an
  open file dialog still took clicks, and the dialog could go behind it.
- **Win32: overlays show in a program that cannot have layered child
  windows.** Windows lets a child window be layered only in a program whose
  manifest names Windows 8 or later, and Aether's own manifest (linked in
  place of MinGW's default since it has had one) names none: built with
  Aether 0.1034.0, every overlay's card, modal, scrim and toast was there,
  took input, answered the driver, and showed nothing on a real screen. The
  backend now asks Windows once (`w32_child_layers`). Where the answer is no,
  a card is a plain child the rest of the window clips to, a modal has no
  scrim (the body is disabled under it; a click on the body dismisses),
  nothing fades, a child's `opacity()` is not shown, and
  `overlay_material_effective` answers `"none"`. Where it is yes, nothing
  changes. `asks/aether-manifest-supported-os.md` asks Aether for the
  manifest. (Found by hand on RexxAE's Vaector.)
- **Win32: a size pinned inside a split view's pane makes room for itself.**
  A pane took its floor from its own `min_width` alone, so a canvas in a tab
  panel asked to be 375 wide in a 318 px pane stayed 318. A pane with a
  pinned size inside it is now at least its natural size along the divider's
  axis, and a size changed with the window up grows the window by what the
  two panes are short, as on GTK4 and AppKit.
- **Win32: a real right click on an AeVG scene's canvas reaches
  `on_secondary_click`.** The canvas's own right-click hook, which every
  `live.vg` scene has, ended the `WM_RBUTTONUP` there, so the
  `WM_CONTEXTMENU` its widget's `on_secondary_click` and context menu wait on
  was never made. The driver calls the closure, so every spec passed.
  `POST /canvas/{id}/rightclick?real=1` now sends the message itself on
  Win32. (Found by hand on RexxAE's Vaector.)
- **Win32: an overlay keeps its size when the window is resized.** Its card
  is a root-level stack, and every root-level stack was resized to the client
  area: at the first resize with one up (a menu bar attached, the window
  dragged) the card filled the window from where it stood, over everything.
  It now keeps its size and follows the corner it was anchored to, as on
  GTK4. A modal's card too.
- **No "Under Remote Control" banner on a build without the driver.** With
  `AETHER_UI_TEST_PORT` in the environment a release build showed the banner
  though nothing was listening, on every backend. The control surface says
  whether it is the real one (`aether_ui_test_server_linked`).
- **AppKit: a split view's pane can grow across the divider.** A pane's own
  `style_height` (side by side; `style_width` one above the other) held the
  whole split view at exactly that, so a size asked for in the other pane
  had nowhere to come from: a canvas in a tab panel beside a 300 pt canvas,
  set 95 taller, grew 24. A pane's own size across the divider is now its
  minimum, as GtkPaned takes it, and a size changed inside a pane while the
  window is up grows the window by what is short.
- **GTK4: a canvas's pointer hooks hear a finger.** `canvas_on_click`,
  `canvas_on_release` and `canvas_on_double_click` passed button 1's press
  and release only, and `canvas_on_move` pointer motion only, so a canvas
  drawn on with them was not drawn on by touch: GTK4 makes no button event of
  a touch. They now hear `GDK_TOUCH_BEGIN`, `_UPDATE` and `_END` of the touch
  that stands for the pointer (the first finger; a second is not a click).
  `examples/touch_demo` and `tests/touch_demo/touch_broadway.py`, which runs
  the app on GTK's Broadway backend and sends it the touch events a tablet's
  browser would, since Xvfb has no touch screen: real GDK touch events, with
  no screen to touch. (Found by RexxAE's Draw, by reading.)
- **`attach_menu_bar(0, bar)` in a `window { }` block did nothing on Win32.**
  The block runs before any application exists and the backend returned for
  an application it did not know; GTK4 and AppKit ignore the handle. 0 now
  means "the application" on every backend: Win32 keeps the bar and puts it
  on the window when it is made. `command_demo`'s spec reads the bar back
  from the window (`/menubar`).
- **A `<use>` with both `transform` and `x`/`y` was placed wrongly** by the
  SVG loader and the transpiler: they put `translate(x y)` outside the
  transform, where SVG has it inside (a `scale(2)` doubles the offset).
- **The sideways wheel never reached a canvas on Win32.** The canvas took
  `WM_MOUSEWHEEL` and not `WM_MOUSEHWHEEL`, so `canvas_on_scroll`'s dx was
  always 0 there. The driver's `/canvas/N/scroll?dx=..&real=1` sends the
  sideways message as well.

- **A key typed with a sheet up no longer reaches the window behind it when
  nothing is shown** (`AETHER_UI_HEADLESS`): AppKit, GTK4 and Win32 each
  present a sheet to nobody then, and a real key (`/window/key?real=1`) went
  to whatever had the focus in the main window; on AppKit and GTK4 the focus
  asked after was the main window's too. The sheet is now where the keyboard
  is, shown or not. Found by Grove (a grid's cursor moved under its own
  dialog). `sheet_demo`'s spec has the case. UIKit and Android not looked at.
- **Win32: a sheet that is dismissed gives the focus back** to what had it
  when the sheet went up. A sheet there is a window of its own, and Windows
  left the focus on the window behind as a whole, so the next key reached no
  widget (AppKit and GTK4 put it back themselves). Seen by Grove headless;
  it happens with the window shown too.

- **A stroke thinner than a pixel is held to a pixel of the buffer it is
  drawn in.** `map_stroke_width` widened it to one canvas unit and faded it;
  drawn at a scale (the own rasteriser on a screen of two pixels to a point)
  a half-point line came out two pixels wide at half strength. The least
  width is now `1 / ctx_drawn_scale`; at scale 1 nothing changes.

- **vg's own rasteriser: a bevel or miter join no longer cuts a hole in its
  stroke.** The pieces of a stroke were to be turned one way round before
  they were filled together, and never were: the test's sum was written over
  two lines, and the second line, beginning with a minus, was a statement of
  its own. A join wound against the segments it lay on cancelled them where
  they met.
- **GTK4: a real pointer's motion reaches a canvas while the driver is on.**
  Every motion was dropped there, to keep out the one GTK makes of a parked
  pointer after a relayout; now only that one is, so a spec can move a real
  pointer (XTEST, xdotool) over a canvas and see the hover.
- **GTK4: the app's shortcuts and `window_on_key` hear a key while a canvas
  that takes keys has the focus**, and the canvas after them unless one claims
  it, as on macOS and Windows. The canvas kept every key to itself.
- **iOS: a dismissed sheet's widgets leave the registry**, as on the other
  backends; `/widgets` went on listing them.
- **GTK4: files dropped on the window arrive.** `on_file_drop` called while the
  window was being built, as apps do, was never attached to it: only the
  driver's drops were heard. `dragout_demo` now drops files with a real pointer
  in CI.
- **Win32: a drag that begins soon after a click is heard.** Windows calls such a
  press a double click, and `on_drag` did not begin from one.
- **iOS: `file_icon("")` is empty**, as elsewhere, a tint is reported as its
  colour, and a tinted icon keeps its tint when it is given another path.
- **iOS and Android: `on_tab_change` runs only when the page changes**, as on
  the desktops; selecting the page already showing ran it again.
- **GTK4: `focus` on a textarea lets it be typed in.** The focus went to the
  scrolled window around the text, and what was typed went nowhere until the
  text was clicked. From Schevana. `textarea_demo` and its spec show it.
- **Windows: files dropped on the window reach `on_file_drop`.** The window took
  drops and nothing heard them: only the driver's ever arrived.
- **macOS: a button given a colour keeps its padding.** It shrank to its words.
- **macOS: `focused_widget` and Tab are about the sheet while one is up**, not
  the window behind it.
- **GTK4: a `gpuview` begins with depth testing off**, and then keeps what the
  program sets, as on macOS. GTK turned it on for every frame with a depth
  buffer nobody had cleared, so a shader over the whole view drew nothing. And
  a ninth `gpuview` no longer leaves the others' callbacks pointing at freed
  memory. Found by Schevana.
- **`build.sh` compiles as `ae build` does**: with the flags `ae cflags` asks
  for (GCC 15 and 16 could pass a wrong constant at `-O2`), and on Windows with
  Aether's UTF-8 manifest where the release has it (0.1027.0), so a program can
  open `café.txt`.
- **Linux: an image is the size `image_size` gives it** when its picture is
  larger; it was its picture's size. A grid's icons too.
- **A datagrid's icons cost less as it scrolls**: a cell takes the picture of
  one that shows the same icon already, in place of decoding it again.
- **macOS: a disabled menu item is grey** and cannot be chosen; it looked like
  any other and did nothing.
- **macOS: `menu_popup` opens at the pointer** wherever its widget is; it was
  off by the widget's place in the window.
- **A filling datagrid fills its region however few rows it has.** One that had
  never held a screenful was only as tall as its rows.
- **macOS: a scrollview in a row takes the room there is**, as on the other
  platforms; it was as wide as its longest line.
- **GTK: outlined canvas text is freed when the canvas is cleared.**
- **A datagrid's text is half way down its row on macOS and Windows**, as it was
  on Linux and iOS; it sat at the top. `vertical-align: top` in a cell's style
  puts it back.
- **The columns a datagrid grows after a sheet is on take the sheet's header
  colours.** They had the grid's own light grey over them.
- **GTK: giving a button the face it already has no longer crashes**, nor does
  moving a face from one button to another.
- **macOS: colouring a button's words no longer draws them over its picture.**
- **macOS: the driver's screenshot has the window's own ground**, which was left
  transparent: a dark window came out as light words on white.
- **iOS: `on_appearance_change` hears the device go light or dark**, and is no
  longer called once just for being registered.
- **Windows: a field's hint can be read on a dark ground**, and a label with an
  indent, or a grid cell with an icon, wraps and is cut with "…" as others are.
- **iOS: a label once underlined or struck through can be plain again.** The
  lines stayed on whatever text it was given next, so a grid's cells kept them
  for every row that scrolled through. The driver's `textDecoration` on iOS now
  says what the label shows, not what was asked of it.
- **GTK4: a shortcut and a `window_on_key` handler are heard in every window**,
  a sheet and a second window too; only the first window had them. Escape
  closes an overlay of the window it was pressed in. The driver's `/focus`,
  `/focus/move` and `/window/key` act on the window the keyboard is in, and
  `/window/key?real=1` no longer says a key was typed into a window that is
  not shown. `sheet_demo` and its spec show it.
- **GTK4: a timer whose work takes longer than its interval no longer stops
  everything else** (finished background jobs, `on_layout`, quitting). `on_frame`
  in a headless app is such a timer when its frames are slow; `background_demo`'s
  spec, run headless, shows it.
- **Windows: `set_text` on a field bound to a state updates the state**, as on
  GTK4 and macOS; **a field hidden while it has the keyboard gives it up**,
  where typing went on into it unseen. `bindings_demo` and its spec show both.
- **`on_hover` works on Windows and on an iPad.** On Windows it was stored and
  never called, for any widget; on UIKit it was called with no value and never
  for the pointer leaving. The driver's `/widget/{id}/hover` now calls it on
  every backend (it only changed colours, so no spec could tell), for the
  widget and what holds it, and `/widget/0/hover` tells them the pointer left.
- **`canvas_on_hover` and `canvas_on_move` go together on one canvas**, and a
  pointer that rests over the canvas is still over it: the hover took the
  canvas's one move handler and counted 80 ms without a move as leaving. On
  macOS a canvas also dropped the areas `on_hover` and the cursor track.
- GTK: a focused textarea leaves Ctrl+Tab and Ctrl+Shift+Tab to the app's
  shortcut or `window_on_key`, as on macOS and Windows.
- GTK: a toast, an overlay or its closing animation that ends after its
  window has closed no longer crashes the app: the window takes its overlays
  with it.
- GTK: an app whose `on_frame` work fills every frame still receives finished
  `background` jobs, `on_layout`, canvas and window sizes, and its own quit:
  they waited for an idle moment that never came.
- **vg: an SVG or an offscreen frame drawn again and again keeps nothing.**
  Each shape the SVG loader drew, each shape with a `style` attribute, and
  each op of an offscreen surface left some memory behind at every paint.
  `currentColor` in an SVG is black, as it is meant to be to begin with.
- **GTK: an app whose windows are all closed ends.** A window opened after
  another had closed could be taken for the closed one, and then its own
  closing was missed: `/windows` said it was open, and the app never ended.
  Closing or showing a window the person had closed used freed memory.
- **macOS: a second window can be minimised**, as on Linux and Windows, and
  `/windows` says when the main one has closed.
- **Windows: a file dialog leaves the app's working folder alone.** After one
  the app was in the folder the person had looked at, and its relative paths
  no longer led anywhere.
- **A text area's and a picker's colours, on GTK4.** `bg_color` and
  `text_color` coloured the scrolled window or the drop-down and not the text
  view or the button that the theme paints over it, so both stayed white in a
  dark app. The caret takes the text's colour too. Found, and first mended, by
  Schevana. `aecs_dark_demo`'s test reads both from the window's pixels.
- **A queued dialog answer is used in a shown window.** `POST /prompts/answer`
  was heard only under `AETHER_UI_HEADLESS`, so a spec with a window on screen
  got the real file dialog, waiting for a person. On all five backends;
  `spec_shown_prompt` covers it. From the Slint ports, for GTK4.
- **A menu popped for a right click opens at the click, on GTK4**, as it does
  on macOS and Windows. It hung under the middle of its anchor, which for a
  list that fills its window was off the window's bottom edge. One popped a
  while after the click opens there too; a button's is under the button still.
  Reported by Grove.
- **Windows: a text area's colours are in the driver's `/screenshot`** of a
  window that is not on the screen. It took them only when it was painted, so
  the picture showed it white.
- **The driver's `/widget/{id}/a11y` gives up to 4095 bytes of a description**,
  not 511. Reported by the Slint ports.
- **A text field as low as it is asked to be, on GTK4.** The theme's own
  minimum (34px in Adwaita) was a floor under `set_height`. `pinsize_demo` and
  its spec have one 22px high. From Schevana.
- **GTK: an item of a popped menu (`menu_popup`) runs when a person chooses
  it.** The menu was taken down before its item was activated, so a click or
  Return on one did nothing; the driver's `/menu` route went round it.
- **GTK: a popped menu whose anchor is destroyed goes with it.** It was left on
  the dead widget and the next `menu_clear` crashed. The driver's `/menu`
  activate closes the menu, as a click does. Found by Grove.
- **Driver: a request holds the modifier keys it names, or none.** Without
  `?mods=` a handler's `modifiers()` read the real keyboard, so a spec's plain
  click was a Cmd-click if somebody at the machine held Cmd. `mods=N` now works
  on every POST, and `/window/key` holds its combo's own. Asked for by Grove.
- **macOS, iOS: a picture decoded in `ui.background` gives its memory back**
  (`vg.image_bytes`, `vg.image_bytes_str`). Each one stayed for good: Grove,
  scrolling through 600 thumbnails, reached 8 GB. Found by Grove.
- **Win32: `widget_shown_rect` works in a window that is not on the screen**
  (`AETHER_UI_HEADLESS`, an ssh session). It said nothing showed, so a drop
  under test found no target, and `datagrid_cell_at` no cell.
- **GTK driver: `/window/resize` answers once the window has the size**, asking
  again where GTK dropped it. Of two resizes a few milliseconds apart the
  second was lost most of the time.
- **GTK: a shortcut has its key before a `window_on_key` handler does**, as on
  the other platforms. A datagrid with the focus claimed Ctrl+A, Space and Ctrl
  with an arrow, and an app's shortcut for one never ran. Found by Grove.
- **`datagrid_cell_picture`: the cell under a picture hears the press**, the
  drag and the menu, and the picture follows its column as it is dragged
  wider. Reported by Grove.
- **Win32: a picture keeps its transparency.** One with a fill or a size drew
  its see-through pixels black. Over other widgets (in a `zstack`, a grid's
  cell) it now covers what it draws and no more, and one taken away frees its
  bitmaps: five GDI handles were lost with each.
- **Win32: `click_through` on an image or a label works for a real press**; it
  reached only the driver.
- **macOS and iOS: `image_size` again resizes the image** by the constraints it
  has. Each call added two more.
- **Win32: a scrollbar given a length keeps it.** It asked for the window's
  spare room as well, and so did the grid round it: `datagrid_set_height(g,
  240)` came out 256.
- **Win32: a screenshot of a window that is not shown stacks widgets as the
  screen does.** They were drawn in the order they were made, so a
  `datagrid_float` was lost under any row the grid made after it. Reported by
  Grove.
- **A shortcut means the same on every platform, or says why not.** Each
  backend read combos its own way: Win32 knew only `Primary` and one order of
  modifiers, GTK4 took `Option` for a key, and `Page Up`, `Backspace` or `[`
  worked in some places only; what was not understood was bound to a key no
  keyboard has. All five now read `shortcut`, `shortcut_when`,
  `shortcut_chord`, menu accelerators and the driver's `/window/key` with one
  parser (`backend/aether_ui_combo.h`), and a combo it cannot understand is
  refused with a line on stderr. `Cmd` off a Mac is still the Windows key, and
  now says so once.
- **Win32: shortcuts on Alt and on F10 fire.** Windows sends those as system
  keys, which nothing listened for. Insert, too, and accented letters.
- **GTK4: `Ctrl+Shift+/` and `Ctrl+Shift+1` fire when a person presses them.**
  GTK hears `Ctrl+?` and `Ctrl+!`. The driver's `?real=1` now sends X key
  events to any window it can, not only to a focused textarea, which is what
  found it.
- **iOS: two-key chords fire** (they were stored and never matched).
- **Windows: a split view gives a hidden pane's room to the other pane.** It
  kept the hidden one's share, and the divider's, empty. Found by Grove.
- **macOS: so does a split view whose divider was put somewhere.** Once
  `split_set_position` had been called, the first pane stayed at that size
  beside a hidden second one. The position comes back with the pane, and a
  split view around this one keeps its own divider where it was. A position
  asked for as a pane is shown, the window resized meanwhile, is kept too.
- **macOS: Shift, function-key and arrow shortcuts work from the keyboard.**
  Shift was dropped from a printable key's shortcut, so Cmd+Shift+Z ran
  undo, not redo, and Cmd+Shift+P did not open a command palette; F1 to F12,
  arrows, Home, End and Page Up/Down matched no shortcut at all. Found by
  Grove.
- **iOS: a grid that fills its region shows its vertical scrollbar.** It was
  squeezed to nothing once the grid had rows.
- **`datagrid_set_height(g, 0)` on a grid that fills its region** gives it
  back the rows that fit. It showed every row it had built, one or more past
  its room, with the scrollbar cut off. `datagrid_demo` now fills its window
  when opened by hand.
- **AeVG: a path drawn again unchanged is not worked out again.** Every
  paint parsed, sampled and mapped every path afresh, and sent its points to
  the canvas as text that was parsed back. A scene now keeps the points of
  what it draws, within a bound of a few tens of megabytes, and hands them
  over as numbers. In the Moi port Daybreak, animating, a frame went from 77%
  of the main thread to 27%. Nothing to change in an app; a backend of one's
  own still gets the "points" text unless it asks for numbers
  (`dispatch.backend_set_flat`).
- **AeVG: `defs()` at every paint no longer leaks.** The markup it parses is
  freed, and an id registered again frees the definition it replaces; both
  were kept, about 10 KB a call. So were a `url(#...)` lookup's id, a gradient
  stop's colour and a stroke's mapped width. Definitions still survive
  `scene_clear`, so a scene redrawn from a model should use the same ids each
  time, or `clip_rect`.
- **Repainting a path, a text or a transform no longer leaks.** AeVG parsed,
  normalised and mapped a path at every paint and freed none of it: about
  40 KB a frame for one path of 200 lines, so an animated scene grew by tens
  of megabytes a second. The same held for the matrices of a `transform` and
  the tree a text is drawn from. So did each shape's
  own copied strings, its node and its group, and on macOS and iOS the font
  name of every text drawn and the words of outlined text. A repainted scene
  now adds nothing. A node a shape verb gave is freed by `scene_clear`, as
  its shape always was. `vg/test/test_paint_memory.ae` checks it.
  Found by the Moi ports.

- **On iOS a datagrid keeps its horizontal scrollbar on a page taller than
  the screen.** The scrollbar was the first thing UIKit squeezed, to 0
  points, and `datagrid_fit_height(g, 300)`, reading that height, made the
  grid 314 high. A scrollbar is no longer squeezed thinner, and
  `datagrid_fit_height` takes a height of 0 as not known.
- **On iOS a split view's divider stops at its first pane's minimum size**,
  as on the other backends; it went below it, and reported that it had.
- **The iOS simulator lane reaches its last demos again.** It stops at the
  first failure, which since 2026-12-08 was `datagrid_demo`. That demo's
  controls now scroll below its grid, `gridfill_demo` and `splitcol_demo`
  fit a phone, and gridfill's spec no longer needs a screen wider than CI's.
  A push that changes any demo the lane runs, or its spec, now runs it; only
  `listbox_demo` did.
- **`set_focusable(button, 0)` takes a native control out of the Tab order
  on macOS.** It did nothing to an NSButton or NSTextField: AppKit decided
  for itself, and the driver's focus order still counted the control. It
  now sets `refusesFirstResponder`, and `set_focusable(h, 1)` gives the
  control its own rules back. The toolbar's single Tab stop depends on it.
- **`set_focusable(button, 0)` no longer stops a button being tapped on
  iOS.** It turned off `userInteractionEnabled` for every view; a control
  now only leaves the keyboard's order.
- **On macOS a plain label is no longer a heading, and a heading is one.**
  `a11y_role(t, "heading")` set AppKit's static-text role, the role every
  label already has, and the driver read that role back as "heading": every
  `text()` reported heading (5 in `a11y_demo`, where only the title is), and
  VoiceOver heard the tagged title as plain text. A heading is now
  `AXHeading` (the role WebKit gives `<h1>`, spoken as a heading and listed
  in VoiceOver's rotor) with "heading" as its role description, and a plain
  label reports no role, as on GTK and Win32. `spec_a11y_demo` counts one
  heading; the overlay spec checks a toast's text is not one.
- **A screen reader hears a toast.** `toast(win, text, ms)` was a label in
  an overlay that nothing focuses, so VoiceOver, Orca, Narrator and TalkBack
  never mentioned it. Each backend now announces the text politely when the
  toast opens (`a11y_announce` from the toast's text widget; UIKit posts
  VoiceOver's announcement directly), and the driver reads it back from
  `/widget/{id}/a11y`. The overlay spec checks it. Win32 and UIKit are
  compiled, not run; Android is not compiled here (toolkit-envy T6, first
  step).
- **A real Escape keypress closes the topmost overlay on macOS and Windows.**
  Only the driver's `/window/key` route did before, so a spec saw a modal
  close that a person's keyboard left open. The key monitor (AppKit) and the
  message loop (Win32) now close the topmost overlay of the window the key
  was typed in, after the app's key handlers and only if none claimed it
  (toolkit-envy T3). The overlay spec drives it with a real key event
  (`?real=1`). The Win32 change is compiled and linked, not run.
- **Escape while an overlay is open reaches the app's key handlers first, on
  every backend.** A handler that uses it (`key_claim`) keeps the overlay
  open, and otherwise the topmost overlay closes. Before this the three
  backends disagreed. GTK closed the overlay before any handler heard the
  key, so a field in an overlay could not clear itself on Escape. The macOS
  driver path took "a `window_on_key` exists" as "the key was used", so any
  such handler kept every overlay open. Win32 closed the overlay even when a
  handler had claimed the key.

- **macOS: Command-C, -V, -X, -A, -Z and Shift-Command-Z work in text fields
  and `text_editor`s.** AppKit gives those keys to a text view only through
  the main menu's key equivalents, and aether-ui's bar had the app menu
  (Quit) alone, so they did nothing: text could not be copied out of a
  read-only editor (found from RexxAE's Draw). Every bar now has the
  standard Edit menu (Undo, Redo, Cut, Copy, Paste, Select All, sent to the
  first responder), after the app menu and a leading File menu; a bar with
  an "Edit" menu of its own keeps it instead, and an Edit item gives up a
  key an app's own menu item has. The driver's real keys reach a hidden
  (headless) window's first responder through those items as well. Checked
  by spec_textarea_demo's Select All case, which failed before.

- **AppKit: every page of a `tabs` fills the tab view, not only the one shown
  at build time.** NSTabView sizes a page by its frame, which a
  constraint-laid-out page does not keep, so a page first shown later (a strip
  click, `tab_select`) kept its content's width: 0 for a page that is just a
  text editor, as in RexxAE's Draw, a label's width otherwise. A page is now
  pinned to the content area each time it is selected, and, like a split
  view's pane, lets go of its content, so a page of one label no longer holds
  the tabs (and a split view around them) to its own size. A tabs now takes
  its stack's spare space as GTK's does. `examples/tabsfill_demo` and its
  spec, which fails on the old backend.

- **AppKit and UIKit pixel readback renders the canvas once, not once per
  read.** `canvas_read_pixel` and `canvas_write_png` replayed the whole command
  buffer into a fresh bitmap on every call, so reading a grid of pixels cost
  pixels x commands (GTK4 and Win32 kept the rendered bitmap). The bitmap is
  now kept per canvas and shared by both calls, and dropped by anything that
  changes the canvas: a command appended (the count moves), `canvas_clear` and
  `canvas_redraw` (a generation moves, so clearing and drawing the same number
  of commands with other content is seen), another size. Measured headless, on
  a 384 x 384 canvas of 322 commands, a grid of 576 reads went from 160 ms to
  0.05 ms on AppKit and from 173 ms to 0.05 ms on UIKit (Mac Catalyst); every
  pixel read is identical before and after (same checksum).
  `tests/test_canvas_readback_cache.c` (ci.sh Phase 1c2b) asserts the shape
  and that changes show on the next read; it fails on the old code.

- **The modifier keys alone reach a canvas.** Shift, Ctrl, Alt and Super
  pressed and released on their own now fire `canvas_on_key` and
  `canvas_on_key_release` with GDK's names (`Shift_L`, `Control_R`, ...),
  left and right told apart, on AppKit (`flagsChanged:`), Win32 (scancode and
  extended bit, `WM_SYSKEY*` for Alt), UIKit and Android; GTK4 already did.
  The driver's `/key?real=1` sends them as platform events (AppKit, Win32,
  GTK4 by XTEST).

- **A `zstack` fills its window on AppKit.** Weighted or filled, it stayed as
  tall as its tallest hugging child (36 pt under a vstack of labels in an
  800 x 500 window): its children now give up their hugging to it, as on
  every other backend.

- **`/screenshot` shows what a GPU view drew** on AppKit and Android. AppKit
  composites each GPU view's frame, then the views above it again; Android
  draws it behind the hole the SurfaceView leaves. Headless, AppKit's
  `/gpuview/<id>/pixel` reads with the size the frame was drawn at, not the
  view's current one.

- **AppKit: a weighted stack in a split view's pane takes the pane's
  leftover.** Next to a fixed-height box, as a grid's host above a query
  box, it stayed at its content height (16 of 544) while the pane's packing
  slack took the rest: the pane's slack (153) was cheaper than an expanding
  stack's (155). An expanding stack's slack is now half a step below its
  parent's wherever that parent's is the cheaper one (a pane, or a column
  stretched across a row); every other layout's priorities are unchanged.
  `splitfill_demo` is the regression test. Its spec fails on the old backend,
  passes on AppKit and GTK4 (cachyos), and the Mac Catalyst probe's new
  `check_split_fill` holds UIKit to it. Registered in `ci.sh` and
  `spec_matrix.sh`.

- **A weighted row of columns fills its stack at any depth on AppKit.** The
  fill-across fix stretched a row's container children to its height, but
  a column grows only by its own packing slack, priced as any expanding
  stack's (155). One stack below the window's root, in a weighted vstack
  (155, a tie) or a split view's pane (153), the parent's slack took the
  leftover and the row stayed at its content height: a sidebar of a rail
  beside a list, in a split pane, was 16pt tall in a 460pt pane. A column
  stretched across a row now prices its slack at 151, below every parent's
  and above a canvas's natural size. `fillnest_demo` (a split pane and a
  nested weighted stack) is the regression; the Mac Catalyst probe holds
  UIKit to it. Found by the SQLite editor port.

- **A split position below a pane's minimum no longer crashes on AppKit.**
  `split_set_position` (or the driver's `split_position`) asked for a
  position under the start pane's `set_min_width`: the minimum held the
  divider there, and the split view asked for the position again on every
  constraint pass until AppKit threw ("more Update Constraints passes than
  there are views"). It now asks at most three times inside layout passes,
  then once after the pass, and keeps where the divider lands, the
  minimum. `splithold_demo`'s split D (a sidebar row sized by `on_layout`,
  120 px minimum) is the regression: 60 stops at 120 on AppKit and GTK.

- **A weighted child's stack expands, and a row's columns take its height,
  on every backend.** `window { vstack { header; weight(body, 1); status } }`
  filled the window on AppKit and stayed at its content height on GTK4, Win32
  and Android (a weight was not counted as expansion, so the stacks above it
  had no leftover to give), and UIKit's packing slack outbid every weight. And
  an hstack's container children took its full height on GTK4 and Win32 but
  were centred at their own height on AppKit when the row's height came from
  `weight()`, and on Android always. Now a weighted child expands its stack
  along that axis and every stack above it, as GTK's expand propagates (GTK4
  through `gtk_widget_compute_expand` in the flex layout, Win32 and Android
  through their greedy/expand walks, UIKit by dropping a stack's slack when it
  holds an expander), and container children fill across (AppKit a
  priority-490 height equality, Android `MATCH_PARENT`).
  `examples/fillacross_demo` + `tests/fillacross_demo` (failing on GTK4 and
  AppKit before; passing on the Android emulator), a Win32 runtime check under
  Wine and a UIKit one in the Catalyst probe (each failing before).
- **`split_set_position` holds, wherever it was called.** Set as the window
  was built, GTK4 scaled it as the window took its size (200 asked, 259 got)
  and AppKit laid the split view out over it (250); a split view's
  `on_layout` never ran on GTK4 or UIKit. Now the start pane keeps the
  position as the split view is laid out again and as the window resizes, the
  end pane taking the change, and a drag's position is kept the same way:
  GTK4 with resize-start-child off and `on_layout` heard through the paned's
  max-position, AppKit with a split view that puts its divider back after its
  own layout (and keeps a drag's position, read in `mouseDown:`), UIKit's split
  view an `AeuiStackView`; Win32 and Android held it already.
  `examples/splithold_demo` + `tests/splithold_demo`, failing on GTK4 and
  AppKit before; passing on the Android emulator.
- **Win32: `canvas_read_pixel` without undefined behaviour.** `255 << 24` in a
  signed `int`, which a UBSan build (zig's) stops on.

- **macOS: a window can be widened past a fixed-size child, and made smaller
  than it started.** A vstack stretches a container child (a canvas, a
  stack, a scroll view...) across its width at priority 750, and `width()`
  pins a widget at 751, so a child that could not stretch pulled the stack,
  and with it the window, to its own width at 750: above the window's own
  priorities (stay-put 500, a user's edge drag 510), so the window had no
  resize handle across and could not be widened at all. sae sizes a page's
  view with `width()`/`height()`, so a three.js page that follows its window
  was stuck at its first width. The stretch is now 490: it fills the row
  whenever the window is wider and never sizes the window. And the window's
  start size, a REQUIRED floor, kept every window from being made smaller
  than it opened; only the driver's own resize retracted it. It is now 495:
  above the stretch, below stay-put, so the start size holds and a user's
  drag beats it (above 500 the window sprang back when the drag let go).
  Driver: `POST /window/resize?...&drag=1` (`uidriver.drag_window`) resizes
  as a user's drag does, at AppKit's drag priority with the floor kept; the
  plain resize, at 800 with the floor retracted, could not see either bug.
  The other backends' resize already is a drag and ignore the flag.
  `examples/fixed_scene_resize` + `tests/fixed_scene_resize` (ci.sh,
  spec_matrix): fails all three steps on the old priorities, passes on
  AppKit and GTK4. The driver specs on macOS, headless: 100 of 102 pass, the
  two others as before (`vg_tooltip` fails on the old backend too;
  `datagrid_demo`'s row-3 step a timing flake, 87 of 87 in three reruns).

- **macOS: closing the last window, Quit, or the driver's `/shutdown`
  returns from `window()`, as GTK's run does.** AppKit's `terminate:` called
  `exit()` from inside the run loop, so whatever a program did after its
  window closed, its state saved say, ran on GTK and never on macOS. The app
  delegate's `applicationShouldTerminate:` now stops the loop
  (`aether_ui_app_quit_impl`) and cancels the terminate: `[app run]` returns,
  the program goes on from its `window()` and ends itself. Verified with an
  app that saves its state as its window closes: by the driver's
  `/window/1/close` and by `/shutdown`, the state was written and the
  process ended.

- **Driver: an answer is written from the HTTP thread, never from the UI
  thread.** Every backend services a request on the UI thread
  (`run_on_ui_thread`), and the handlers wrote the answer there, so a large
  one held the UI thread in `send()` until the client read it, up to the 5 s
  send timeout per stall, then cut it short. A client on the UI thread itself
  can never read it: sae's control bus forwards `@ui GET /widgets` from the UI
  thread and reads the answer a tick at a time, and spraedsheet's /widgets
  (345 KB) is larger than FreeBSD's loopback buffers (32 KiB sent, 64 KiB
  received, grown only as the reader reads), so spraedsheet's
  `spec_app_sheet_bus` got "the UI driver did not answer in 10 s" on FreeBSD
  (Linux's larger loopback buffers hid it). A handler now builds its answer in
  the request's own buffer, and `handle_request` writes it and closes the
  connection from the HTTP thread once the handler has returned. Verified on
  FreeBSD 15.1 (GTK 4.20): `spec_app_sheet_bus` passes, and sae's
  `tests/run_all.sh` on this driver.

- **GTK4 driver: an action whose handler destroys its own widget no longer
  touches freed memory.** The driver's toggle, click and submit ran the
  widget's handler with no reference held; a handler that re-rendered the list
  the widget sat in (ticking a task) freed the check button inside its own
  `set_active`, which then notified it: a SIGBUS in `g_signal_emit` on FreeBSD
  (sae's spec_pomatez), silent on glibc. The action now holds a reference.
  `selfrebuild_demo` guards it; the ghostbsd repro (sae spec_pomatez) went
  from 8 passing, 10 failing and a SIGBUS to 10 passing.
- **Win32: four divergences from GTK4 and AppKit that sae's specs found.**
  `focus(stack)` no longer takes the keyboard for a stack (or label, divider,
  image) that `set_focusable` has not made focusable, or has taken it from
  again; `SetFocus` took any window. The driver's `POST /widget/{id}/submit`
  runs the field's `on_submit` directly instead of posting a Return that went
  through the window's key handlers first, where a focused grid (or any widget
  whose handler claims Return) took it. A key named with `Primary` (the
  driver's `Primary+K`) is resolved to Ctrl before it meets a shortcut or a
  chord, as registrations always were. A scrollview's document is as tall as
  its content and no taller, as GTK4's viewport and AppKit's document view
  leave it, so a spacer / canvas / spacer row in a page shorter than the
  window keeps the canvas's size (400 x 449 became 400 x 400). The two
  `-Wall -Werror` failures on MSYS2 (an unused `aeui_sb_fraction`, a
  truncating `snprintf` in the driver's key path) are gone, and ci.sh's
  Win32 cross-compile gate now compiles at -O2, where those warnings live.
  Specs: `focusable_demo`, `scrollcanvas_demo`, and a `Primary` chord in
  `shortcut_demo`, each failing on win11 before and passing after.

- **win32: `set_hidden` no longer lays out every ancestor stack per call
  (#206).** In a stack it requests the layout (the queue `add_child` uses), so
  hiding or showing a dozen sections of a long column lays it out once per
  turn of the run loop. `benchmarks/hidden_bench.ae` (16 of 20 sections, ~650
  widgets, win11 headless): hide ~2.0 s -> 30-65 ms, show ~2.2 s -> ~200 ms.
- **win32: `apply_styles` ~10x faster (#205).** A label refitting to its new
  font requests its stack's layout instead of running it (so does
  `text_set_string`); fonts come from a cache, one per distinct LOGFONT; an
  unchanged corner radius keeps its region; nothing is invalidated that cannot
  be seen (a window not shown yet, a hidden section). `benchmarks/styles_bench.ae`
  (~650 widgets, win11 headless): first apply ~2.2 s -> ~250 ms, later ones
  ~260 ms -> ~25 ms.

- **win32: a canvas with no scroll or key-up handler crashed on the mouse
  wheel or a key release (#213).** `aether_ui_canvas_create_impl` grows its
  table with `realloc` and filled each field by hand, and the list missed
  `on_canvas_scroll` and `on_key_release`: a canvas in memory the table grew
  into read a stale pointer. The slot is zeroed whole now (GTK4's too).
  `tests/canvasinput_demo` sends a real `WM_MOUSEWHEEL` and `WM_KEYUP` to the
  ninth canvas; with the old initialisation and the grown memory dirtied, the
  app died on the first one.
- **Canvas key names keep Shift and punctuation, and a key canvas gets Tab,
  everywhere (#214).** Win32 named canvas keys with a table of its own that
  lower-cased every letter and dropped every punctuation key; it now names them
  as its `window_on_key` does ("A", "comma", "exclam", F1..F24). UIKit and
  Android named punctuation by its character (","), now by GDK's word as the
  desktops do, and UIKit kept Shift out of a letter. On Win32 only the canvas
  registered last skipped the dialog manager, so with two key canvases Tab
  never reached the first; any canvas with a key or text handler takes every
  key now (`WM_GETDLGCODE` claims Tab), as GTK4's and AppKit's do.
- **win32: a layout pass re-entered for the same stack no longer finishes with
  the older pass's positions (#209).** A child's `SetWindowPos` sends it
  `WM_SIZE`, and a resize callback there (a canvas setting a split position)
  could lay the same stack out again; the interrupted pass then placed the rest
  of the children from its stale state, and a splitview's second pane sat over
  the first. Each widget carries a layout generation; a pass that finds it
  moved after a `SetWindowPos` stops. `examples/splitreenter_demo` +
  `tests/splitreenter_demo`.

- **The driver's client sockets are bounded (5 s).** The server answers one
  connection at a time, and a client that connected and never sent held every
  later request for good (a port probe, a harness that died between connect
  and send); with every answer now written from the UI thread, one that stopped
  reading a large answer would also have held the UI in `send`. Reads and
  writes time out. `tests/driver_threads/silent_client.py` (ci.sh Phase 5e5c):
  without the bound the second client is never answered.
- **AppKit: a real canvas key to a visible window that is not the key window
  arrived twice.** `aeui_driver_deliver_key` ran the key-window path again
  after NSApp had delivered the key; canvasinput_demo's spec failed 8 checks
  (ci.sh Phase 5e12b).

- **AppKit and Win32: the driver read widgets off the UI thread, and AppKit
  crashed for it.** sae-driver died in `objc_release` while spraedsheet's
  spec_sheet walked Tab (2026-11-05): the driver's HTTP thread read
  `-[NSTextField stringValue]` while the main thread put a field editor away,
  and its per-request autorelease pool released an object the main thread had
  already freed. The two backends answered reads on the HTTP thread on the
  belief that their toolkits tolerate it; the Main Thread Checker flags every
  AppKit hook (16 distinct calls in one `/widgets`), and Win32's text hook
  copied a `text_cache` that the UI thread frees on every text change. Both
  now supply `run_on_ui_thread`, as GTK4, UIKit and Android did, so every
  request is answered on the UI thread; the shared server reads the request on
  its own thread first, so a slow client does not hold the UI in `recv`.
  AppKit's screenshot no longer `dispatch_sync`s onto main from main.
  `tests/driver_threads` (ci.sh Phase 5e5c) keeps two readers on
  focus_order_demo's text fields while a third client Tabs through them,
  under NSZombieEnabled and the Main Thread Checker on macOS: the old code
  aborted on the first request, or trapped on a zombie within a second; the
  Win32 runtime test (Wine) checks a request waits for a busy UI thread.

- **GTK: a widget with edge insets reported its box shifted and grown by
  them.** The driver's x/y/w/h for a widget given `edge_insets` (directly or
  by a style sheet's `st_insets`) took `gtk_widget_compute_bounds` and
  subtracted the insets from its origin, adding them to its size. That box is
  already the border box, padding included (GTK 4.6.9 and 4.22.4 alike,
  measured), so the widget read its own inset left of and above where it is
  and that much wider and taller: `split_demo`'s root, 640 wide with a 12 px
  gutter, read x -12 and w 664, and AppKit and Win32 read 0 and 640. Now it
  reads 0 and 640 on GTK too. In ae3d's editor, the inspector's pane read as
  starting 14 px inside the viewport's, and two buttons with different
  insets in one column read two left edges (ae3d#885). `split_demo`'s spec
  checks the root's frame and the splitview inside its gutter.

- **GTK: a toggle (check or radio button) reported no accessible name.**
  The driver read a name from a button or a text only; a `GtkCheckButton` is
  neither, so a labelled `toggle` had no `a11y_name` on GTK (AppKit, Win32 and
  UIKit already read the control's own text). It now reads its label.

- **UIKit: a toggle reported no accessible name either.** A `UISwitch` has no
  title, and the label `toggle` was made with was dropped, so `a11y_demo`'s
  spec failed on the iOS simulator once it gained its toggle (and the
  simulator phase stopped before `vg_chart_demo` and the three after it). The
  label is now the switch's `accessibilityLabel`, what VoiceOver says for it,
  and the driver reads it as the name.

- **`examples/cssbatch_demo` builds under Aether 0.853.** It wrote
  `scrollview {`, which aether#3188 makes an error (a function's name alone
  calls nothing); it is `scrollview() {`.

- **gtk4: a driver request is bounded by a frame, not by thirty-two.** The
  layout settling before each request (`aeui_drv_settle_layout`, ebee1c96)
  ran the main loop for up to 32 rounds, each round dispatching whatever was
  ready. In an app whose frame timer is due again the moment its frame ends,
  that is 32 frames per request: ae3d's editor draws a frame in 250 ms under a
  software rasteriser, so a request took eight seconds, the client's timeout
  fired, and the abandoned requests queued behind each other until the app
  answered none. The loop now also gives up after 30 ms (once the allocation
  is made and a round has run). `examples/settle_demo` +
  `tests/settle_demo`: a 120 ms frame on a 16 ms timer; a request took 4095 ms
  before and 361 ms after (aether-linux, GTK 4.6).

- **A datagrid cell whose style changes is redrawn.** The style cache keyed
  on a djb2 hash computed in a 32-bit int: `h * 33` overflowed, most long
  style strings hashed negative, every negative hash became 1, and a cell
  switching between two such styles kept the first through any refresh
  (sae's sorted spreadsheet: a red cell that should have turned green). The
  hash is now 64-bit, reduced mod a prime below 2^30, combined with the
  string's length, bytes read as 0..255.
- **GTK4 sliders no longer draw their value** beside the track (a grid's
  horizontal scrollbar showed "0.0"); no other backend's slider draws one.
- **on_focus_change no longer sees focus "nowhere" mid-move.** AppKit
  passes the first responder through the window on its way to the next
  view, and a check then closed a grid's editor as it opened (flaky). macOS
  and GTK4 now check once, on the next turn of the loop, where focus came
  to rest.
- **Punctuation keys have the same names on every backend: GDK's.** GTK4
  said `"comma"`, AppKit and Android `","`, and Win32 reported punctuation
  not at all and a shifted letter in lower case. AppKit, Android and Win32
  now name a printable key as GDK does (`"comma"`, `"exclam"`, `"A"`), Win32
  through ToUnicodeEx with the layout and shift.
- **Win32's driver `/widget/{id}/focus` goes through `focus()`**, so what
  watches focus hears it.
- **macOS: function keys have names.** A key handler was given F1-F12 as
  the private-use characters AppKit reports for them; they are now "F1" to
  "F12", as on GTK, Win32 and Android, and the driver's "f2" arrives as "F2".
- **The driver's `/double_click` runs on the UI thread on macOS and
  Win32.** It called the app's closure on its HTTP thread there, so a
  double click that built a widget aborted on AppKit (and on Win32 made a
  window no message would reach).
- **Win32's driver offers Escape and Tab to shortcuts and key handlers
  first**, as a real keystroke does, before dismissing an overlay or moving
  the focus.
- **`width()` / `height()` called a second time now take effect** on
  GTK4, AppKit, UIKit and Win32 (a grid column widened by a drag kept its
  old width). GTK4: a size request is both axes, and each call passed -1
  for the other, so `height()` after `width()` (or the reverse) cleared the
  first; and a truncating label given a width is now that wide, not its
  natural text width. AppKit and UIKit added a second required width
  constraint beside the first, and the toolkit broke one at random; the
  call now moves its own constraint. Win32 stored the new width but laid
  nothing out again; it now queues a layout of the parent.
- **aether-ui's CI runs on FreeBSD.** ci.sh knew Darwin, Linux and
  Windows only ("unrecognized platform 'FreeBSD'"); FreeBSD's GTK4 now takes
  the Linux path. With it: every bash script's shebang is `#!/usr/bin/env
  bash` (FreeBSD's bash is /usr/local/bin/bash, so ci.sh and the transition
  tests could not start); the unit-test links use `$HOST_CC` ($CC, else gcc,
  else cc: FreeBSD has no gcc); and a self-quitting app runs with the display
  it is given rather than headless whenever one is set (a box that starts
  its own Xvfb, as ghostbsd does, read every width as 0 in panelsize_demo
  and insets_demo). Full ./ci.sh on ghostbsd (FreeBSD 15, GTK 4.20): all
  phases green, 444 checks (with aeb linking through $CC, aeb c878649).
- **The GPU demos link on Windows**: they linked `-lGL`, which Windows does
  not have; there it is `-lopengl32`.
- **An Android slider reads back the value it was set to.** A SeekBar has
  SLIDER_STEPS positions, so over a large range a programmatic set came
  back rounded (90,000 of 100,000 read 90,002); while the thumb stays on
  that step the getter returns the value set, as Win32's does.
- **A hidden vg text no longer draws, and a text is tracked like any
  shape.** The flush handed text to `flush_text` before tracking and the
  visibility check, so `visible_when` could not hide a text and its when(),
  bindings and click handlers never ran (`test_vg_when`).
- **`bind_text` sets a button's caption**, not only a label's, on GTK4,
  AppKit and UIKit (Win32 and Android already did); `bindings_demo` binds
  one.
- **GTK4 secure fields take driver text**: `set_text` (the driver's and the
  ABI's) and `get_text` skipped GtkPasswordEntry, which is a GtkEditable but
  not a GtkEntry.
- **GTK4 `text_wrapped` wraps at its width.** The size request was only a
  minimum, so a stack stretched the label across the row, and stock GtkBox
  measured its height at the row's width (one line) and then gave it that
  line's width. The label's natural width now sits below the request, and a
  stack holding one gets the flex layout, which measures a child that does
  not fill at its own width (`aeui_child_cross`). `typo_demo`'s spec now
  checks the geometry, not only the wrap flag: 120 px wide and several lines
  where it was 503 x 16.
- **ci.sh stops every app it launches, and everything under it.** Through
  `launch_xvfb` (a shell function), `$!` was the subshell, so killing it
  left xvfb-run, its Xvfb and the app running: one of each per smoke and
  driver phase per run. A 2 GB container ran out of memory in the next
  build (cc1 killed) and ae-x64 had 75 left over. `kill_tree` sends TERM to
  the whole tree, then KILL to what outlived it (an app that survives TERM
  keeps xvfb-run, a /bin/sh waiting on it, alive too).
- **A picker's on-change runs once per pick, and never for adding items.**
  GTK4: appending the first item moves a GtkDropDown's selection from none
  to 0, which it reports as `notify::selected`, so the app's handler ran
  for an item it was only adding (sae's life page loaded its first pattern
  twice); `picker_add` now blocks it, as AppKit, Win32 and the drawn picker
  add silently. Win32: the driver's `set_value` fired on-change after
  `picker_set_selected` already had, so one pick ran the handler twice.
  `examples/picker` counts its changes and `spec_picker` wants 0 after
  startup and 1 after a pick.
- **GTK4 pictures keep their own size** (`image`, `image_from_bytes`). A
  GtkBox fills each child across and a GtkPicture then scales up to the
  row, so a 2x2 image in a vstack came out 800 wide (sae's spec_raster).
  Pictures are start-aligned, as AppKit's leading-aligned stacks leave an
  image view at its picture's size.
- **Spacers take a stack's slack before a canvas does, and share it
  equally, on every backend.** `hstack { spacer; canvas; spacer }` keeps the
  canvas at its requested size, centred; a canvas with no spacer beside it
  still fills. Each backend was wrong its own way: GTK4 split the slack
  three ways (a 400 canvas came out 533, sae's corpus pages), Win32 gave it
  all to the canvas and none to the spacers, UIKit split it unevenly, and
  AppKit gave it all to the first spacer (so nothing centred). GTK4's flex
  layout now ranks an explicit weight, then a spacer, then a child that
  merely expands, and a stack gets that layout when a spacer joins it;
  Win32 drops the canvas's automatic greed in a stack with a spacer; AppKit
  and UIKit hold sibling spacers equal. `examples/spacercanvas_demo` and its
  spec (ci.sh Phase 5e9d, the iOS simulator phase, the spec matrix) read
  the geometry back. GTK4's flex layout prints its decisions under
  `AEUI_LAYOUT_DEBUG`, like Win32's.
- **A text's transform survives vg's live (deferred) path** (`vg/module.ae`).
  The flush rebuilds a text as its own `<text>` (`flush_text`, and
  `_emit_text` for its shadow) instead of going through `apply_cached_style`,
  and dropped the element's cached transform on the way, so a text given
  `transform(...)` (as sae composes its groups' transforms onto each element)
  was drawn where it was made while rects and circles moved. Both rebuilds
  now carry it. From sae's `asks/aether-ui-vg-text-transform.md` (its
  spreadsheet's columns), whose patch this is. `vg/test/test_vg.ae` checks
  the text and its shadow dispatch 100 to the right; `vgpaint_demo` scene 6
  reads the moved text's ink back as pixels.
- **macOS `/canvas/{id}/pixel` sees text** (`backend/aether_ui_macos.m`).
  `canvas_read_pixel` replayed into a bitmap without pushing an
  `NSGraphicsContext`, and AppKit draws strings into the current one, so
  every glyph went nowhere and a pixel probe of text read the ground under
  it. `canvas_write_png` already pushed one; both now share
  `canvas_replay_offscreen`. Found because scene 6's spec saw no ink at all
  on macOS, before or after the transform fix.
- **`ae cflags` include filters keep `-idirafter DIR` pairs** (`build.sh`,
  `ci.sh` Phase 1e2, `tests/test_driver.sh`, `tools/ios-app.sh`). Aether
  0.801.0 moved the runtime and std header directories from `-I` to
  `-idirafter`, so the `-I`-only filters lost `aether_panic.h` and every
  `build.sh` compile (the retention probe, the iOS simulator link) failed.
- **`tools/android-apk.sh` grants `extern`** (`--with=fs,net,os,extern`).
  Aether 0.801.0's structured grants (#2709) refuse an `extern` in an
  `--emit=lib` build without it, so every APK build failed at step 1.
- **ci.sh Phase 1e3 checks the Android library for `aether_main`**, the
  `--emit=lib` entry the shim starts the app through since the 0.791 move,
  not the old `aether_aeui_app_main` (now only a weak fallback).
- **`tests/undo_stack`, `tests/undo_group`: the global is `undo_total_`, not
  `n`.** On Aether 0.801.0 a program's top-level `var` leaks into imported
  std modules' function bodies, and std.fs's own `n = ...` local failed to
  type-check against it, taking the whole `aeb .all.ae` fan-out down
  (`asks/aether-program-global-leaks-into-module-scope.md`).

### Added

- **`examples/vgpaint_demo` + `tests/vgpaint_demo`, and
  `vg/test/test_vg_live_paint.ae`.** Five live scenes (gradients, clip paths,
  CSS, right/double click, group opacity) read back as pixels through the
  driver: ci.sh Phase 5e9c, the spec matrix (`vgpaint`) and the iOS
  simulator phase; the unit test (Phase 0) pins the dispatch order headless.

- **vg: `defs(markup)`, `css(text)`, `clip_path(ref)`, `css_class(names)`,
  `css_id(name)`, and `opacity()` on a `g()`, on the live path.** `defs`
  registers gradients, clip paths and filters on the scene (`fill("url(#id)")`
  then paints them); `css` registers type, class and id rules, applied by
  specificity (type < class < id, the shape's own modifiers above every rule;
  among one shape's classes the one named last wins a tie, the same selector
  declared twice merges with the later declaration winning). `clip_path` on a
  shape or a `g()` draws it inside a group layer clipped to the `<clipPath>`
  outline (rect, circle, ellipse, polygon, polyline and path children, its
  `transform`, `clipPathUnits="objectBoundingBox"` on shapes, `clip-rule`),
  in the shape's own user space. `opacity(a)` on a `g()` composites the
  group's shapes into one layer painted once at `a`, so overlapping children
  no longer show through each other. A shape's `on_right_click` and
  `on_double_click` now fire (live.ae wires the canvas hooks). CSS `#id`
  rules now match on the loader path too.

- **`canvas_clip_path`, `canvas_on_right_click` and
  `canvas_on_double_click`, on all five backends.** `canvas_clip_path(cid,
  even_odd)` intersects the clip with the current path (scoped, like
  `canvas_clip_rect`, by the enclosing `canvas_group_begin`/`end`): cairo
  `cairo_clip`, CoreGraphics `CGContextClip`/`EOClip` (AppKit and UIKit),
  Skia `clipPath` (Android), GDI+ `GdipSetClipPath` and, on the legacy GDI
  renderer, a polygon region with the clip saved and restored around each
  group. The click pair fires `(x, y)` canvas-local: a right click on the
  secondary button's release (GTK4 legacy button-3 controller, AppKit
  `rightMouseUp:`, Win32 `WM_RBUTTONUP`), or a long press / pointer secondary
  click on touch (UIKit recognisers, Android `GestureDetector` and
  `ACTION_BUTTON_RELEASE`); a double click by the platform's own count and
  timing (GTK4 double-click time and distance, AppKit `clickCount`,
  `WM_LBUTTONDBLCLK`, UIKit `tapCount`, Android `onDoubleTap`). The driver
  reaches them with `POST /canvas/{id}/rightclick` and `/dblclick`
  (`AETHER_DRV_CANVAS_RIGHT_CLICK` / `_DOUBLE_CLICK`). `ui.canvas_clip_path`,
  `ui.canvas_on_right_click`, `ui.canvas_on_double_click`.

- **`vg.image(x, y, w, h)`: a raster element in an AeVG scene, on all five
  backends.** `image_pixels(buf, pw, ph)` draws an RGBA8 buffer the caller
  owns and updates in place; `image_bytes` / `image_bytes_str` decode PNG,
  JPEG, GIF or BMP through the platform (`aether_ui_image_decode_rgba_impl`,
  new on GTK4, AppKit, Win32, UIKit and Android); `image_fit` takes
  `image_fill`'s vocabulary (stretch, contain, cover, original). The element
  is transformable, hit-testable and has opacity like any shape; the blit is
  each backend's existing scaled image draw. `vg.backend.dispatch` gains an
  image closure (`backend_set_image`, `dispatch_image`) beside the op switch.
  Shared helpers `aether_ui_image_from_bytes_ptr`, `aether_ui_string_ptr`
  and `aether_ui_rgba_unpremultiply`; `ui.image_from_bytes_ptr`.
  `vg/test/test_vg_image.ae` (Phase 0) and `tests/vg_image_demo` (pixels
  read back through the driver).

- **`tools/ios-app.sh`: an aether-ui app on a real iPhone/iPad.** Builds the
  app for arm64 iOS with the UIKit backend, links it in a throwaway Xcode
  project that Xcode signs with automatic signing (a free personal team
  works; the team id is read from the signing certificate), installs with
  `devicectl`, and launches with the driver's port when
  `AETHER_UI_WITH_DRIVER=1`. The bundle carries the app's files under
  `files/`, and the UIKit backend changes into that folder at start-up.

- **`AETHER_UI_TEST_PORT` overrides the driver port everywhere**: the test
  server, `tests/lib/uidriver.ae`, `tests/run_spec.sh`, `spec_matrix.sh` and
  `ci.sh`, so several targets can be driven at once (an `adb forward` holding
  9222 no longer breaks every desktop phase).

- **The "Under Remote Control" banner on UIKit**, as AppKit and Android
  already had: a real, sealed widget first in the window body.

- **A display-synced frame clock, `ui.on_frame(fn |t_ms|)`, and a one-shot
  timer, `ui.timer_once(ms, fn)`, on all five backends.** `on_frame` runs once
  per display frame until `frame_cancel(id)`: GTK4's frame clock, a
  `CADisplayLink` from the screen on macOS 14+ (`CVDisplayLink` before) and
  iOS, Android's Choreographer (`AChoreographer_postFrameCallback64`), and
  `DwmFlush` on a helper thread on Win32. The subscribers, the timestamps
  (monotonic ms, strictly increasing) and a timer fallback for a display that
  stops delivering (an unmapped GTK window, a sleeping display, a Windows
  session with no compositor) are shared, above the ABI; `frame_source()`
  reports the effective clock. `timer_once` cancels before it runs its block,
  so it runs once however slow the block is. `examples/frametick_demo` and its
  spec; the parity check now also fails an ABI entry point defined nowhere and
  a native-only one (the frame clock's) defined in a shared source.

- **Android backend, stage 2 pass C: drawing. The backend has no stubs left**
  (321 real functions plus the 6 documented tray no-ops). The canvas replays
  its command buffer through `android.graphics.Canvas` (Skia) in a new
  `AetherCanvas` view, onto a retained Bitmap like GTK4's paint surface, with
  cairo's conventions where Skia's defaults differ (miter limit, zero-width
  strokes, full-turn arcs, group opacity, gradient spread); pixel readback,
  PNG export and the golden-image gallery work (Android goldens blessed in
  `tests/goldens/android/`). `gpuview` is a `SurfaceView` with an EGL
  (GLES 3, else 2) context. Across the whole spec matrix on the emulator lane,
  79 of 84 suites pass; the five red ones are narrow-screen layouts in
  stroker/vg3d/tumbling_cube, env not forwarded to two apps, and no FFmpeg for
  Android (video_frame).

### Fixed

- **vg: a live scene lost its gradients, clip paths and CSS on its first
  resize.** `vg.scene_set_ctx` swapped in a fresh `AevgContext` (the resize
  hook in `vg/live.ae` builds one for every new canvas size, and AppKit fires
  one as the canvas is first laid out), and a fresh context has empty
  registries, so `fill("url(#id)")` painted the black fallback and class
  rules stopped applying. The new context now shares the old one's
  definitions (`context.ctx_adopt_defs`). This is what sae's ask
  (`asks/aether-ui-vg-gradients-live-path.md` in sae) reported.

- **Win32 (GDI+): a gradient fill no longer escapes the clip it is drawn
  in.** Both gradient fills clipped to their path with `REPLACE` and then
  `GdipResetClip`, which threw away the scene's viewport clip (and now any
  clip-path) for the fill and for everything after it. They intersect, and
  put the previous clip region back.

- **UIKit layout:** canvas resize passed integer sizes where closures take
  doubles (vg scenes kept a stale viewBox); opaque canvas views showed stale
  frames; stacks gave spare space to the first child (a button row
  stretched "Reset"); the page body did not fill the screen or respect the
  system margins.
- **AppKit stack packing now matches GTK4, Android and UIKit:** children keep
  their natural size and pack at the start unless something expands
  (spacers, weighted children, canvases); the equal-width button chain and
  the equal-height row chain are gone (`distribution(row, 1)` or `weight()`
  still give equal shares). A weighted stack still takes its parent's
  leftover space (min_size).
- **Background completions under `AETHER_UI_HEADLESS` on Win32 and macOS:**
  the main-thread poster was never installed when headless, though both
  backends run a loop there, so `ui.background` completions never arrived.
- **Win32 driver keys** are lower-cased like real keystrokes, so a driven
  Ctrl+K matches `on_key`'s `"k"`.
- **Windows link of contrib libraries:** `build.sh` puts `-Wl,-Bdynamic`
  before them, as `ae cflags --libs` ends in `-Wl,-Bstatic` on MINGW.
- **Android starts an app through `aether_main`/`aether_main_exit`**
  (`--emit=lib`, aether#2489) instead of renaming its `main()`, so the
  Aether start-up (args, actor scheduler) runs; finishing uses `_exit(0)`,
  fixing a FORTIFY abort in hwuiTask0 on every finish. `tools/android-apk.sh`
  now requests INTERNET by default (`ANDROID_NO_INTERNET=1` opts out; refused
  with the driver), and takes `ANDROID_EXTRA_SOURCES`.

- **Chrome faces read "middle" on every backend:** `ui/chrome.ae` passed
  `text_anchored` its anchor and label in the wrong order.

- **Android backend, stage 2 pass B: navigation and system.** 104 more ABI
  functions are real (272 of 327; only canvas, gpuview and
  `fire_double_click` remain, for pass C): tabs, navstack, split view,
  sheets and extra windows (as `Dialog`s), overlays with real `RenderEffect`
  blur, menus (the action bar's options menu, `PopupMenu` for dialogs and
  context menus), shortcuts and key handling through `dispatchKeyEvent`,
  alert, the Storage Access Framework file pickers (modal; the shared
  `/prompts` queue when headless), clipboard, `open_url`, notifications on an
  app channel, dark mode, a virtualised `native_list` (`ListView`),
  `native_view` (a `SurfaceView`, new native-view kind 5), drag-reorder, file
  drop, CSS classes and seals. The tray family is a documented no-op, as on
  UIKit. On the emulator lane 57 example suites pass with none failing.

- **Android backend, stage 2 pass A: the everyday widgets and styling.** 102
  more ABI functions are real (168 of 327): text fields, secure fields, text
  areas, toggles and radio groups, sliders, pickers (`Spinner`), progress
  bars, scroll views, grids, forms, images (`BitmapFactory`, all four fills,
  tint), the `set_*`/`get_*` styling and sizing family, `on_*` events, focus,
  bindings and a11y. One Java listener (`AetherListener`) carries every View
  event to a single native dispatch; `AetherA11y` reports roles. Units are dp
  throughout, like points on AppKit/UIKit, and kind names follow GTK4/AppKit.
  22 example specs pass on the emulator lane (`aelane android`), from
  calculator and bindings to imagefill and a11y; the rest wait on pass B or C
  families. `tools/android-apk.sh` now ships an app's resource files as assets.

- **An Android backend, stage 1** (`backend/aether_ui_android.c`, design in
  `docs/design/android-backend.md`): android.widget Views driven from C over
  JNI, a ~110-line Java shim (`backend/android/`), work from actors, timers
  and the driver reaching the UI thread through an `ALooper` pipe, and an APK
  built without Gradle by `tools/android-apk.sh` (installed in small pieces by
  `tools/android-install.sh`). `examples/counter` runs on a Pixel 6a
  (Android 16) and the new `spec_counter` passes 4/4 through
  `adb forward tcp:9222`; the driver gains `GET /screenshot` there too. 66 of
  327 ABI functions are real; the other 261 log "unimplemented" once each and
  are listed for the next passes. ci.sh Phase 1e3 builds it with `-Werror`
  when `AETHER_ANDROID_SYSROOT` is set.

- **`ui_batch() callback { … }`: set several state cells as one change.**
  Observers (`computed_s`, `each_bind`) run once each when the outermost
  batch closes, so a computed cell over two inputs set together recomputes
  once and never sees one new input with one old one. The observer table moved
  out of the four backends into `ui/module.ae`; a backend now only calls
  `aether_ui_state_notify(handle)` after each set (`aether_ui_state_on_change`
  is gone from the ABI). `each_bind` stops when its group's container is
  destroyed. Gated by `tests/state_batch`.
- **`GET /opened_urls`.** Under `AETHER_UI_HEADLESS`, `open_url` records the
  URL instead of handing it to the OS on all four backends, and the driver
  lists them in order (`spec_openurl_demo`).
- **Scripted answers to headless dialogs: `POST /prompts/answer` and
  `GET /prompts`.** Under `AETHER_UI_HEADLESS` a file dialog answered `""`
  without asking anyone, so no spec could reach an app's "user picked a
  file" branch. Now `POST /prompts/answer?kind=open|save|folder&value=<path>`
  queues an answer (FIFO per kind) that the next headless `open_file`,
  `save_file` or `pick_folder` returns; with none queued it still cancels.
  `GET /prompts` lists every dialog asked for, in order, alerts included,
  with title, start folder / default name / message, the answer and whether
  it was scripted. One queue for all four backends, in
  `aether_ui_system_extras.c`; uidriver gains `answer_prompt` and
  `prompts()` (`spec_prompt_demo`, `examples/prompt_demo`).
- **`background_for(owner, work, done, dropped)`, `background_cancel(job)`,
  `background_cancelled(job)`.** Background work owned by the widget it
  updates: when the work finishes after its owner was destroyed, or after
  it was cancelled, the result goes to `dropped` instead of `done`, so it is
  still freed but no dead widget is touched. `work` receives the job id and
  polls `background_cancelled` to stop early. `background` is unchanged.
  Gated by `tests/background_for`.
- **`aether_ui_menu_item_set_label`** (ABI): relabel a menu item in place,
  keeping its closure; on all four backends and the driver's side-store.

- **`grid(cols, rs, cs) { ... }` fills itself, and `equal_cells()` makes a
  keypad.** A grid took children only through `grid_place(row, col)`;
  widgets built inside its block were never put in a cell. Now each child
  added to a grid takes the next empty cell, row by row (cells already
  `grid_place`d, spans included, are skipped), on AppKit, GTK4, Win32 and
  UIKit. `equal_cells()`, an in-block modifier (C:
  `aether_ui_grid_set_uniform`), makes every column one width and every row
  one height with children filling their cells (GtkGrid homogeneous,
  NSGridView fill placement plus equal-size constraints, Win32 the grid's
  area dealt out evenly); a plain grid still sizes tracks to content, as a
  label/field form wants. `examples/calculator` is now one
  `grid(4, 4, 4) { equal_cells() ... }` instead of four `hstack` rows, and
  its spec checks the 4x4 geometry over the driver.

- **`ui.background(work) callback |result| { ... }`: work off the UI thread,
  completion back on it.** Aether's `std.worker` runs a closure on a pool
  thread and hands its result to a completion, but leaves reaching the UI
  thread to its host, and no backend had installed that poster: a
  completion queued for a drain nobody called, so the OpenDisk port scanned
  a disk on the UI thread in 15 ms timer slices. Each backend now installs
  its poster at `app_create` (GTK4 `g_idle_add`, Win32 a `PostMessage` to a
  message-only window, AppKit and UIKit `dispatch_async` to the main queue),
  `ui.background` wraps `worker.run` on top of it, `ui.background_detached`
  drops the result, and `ui.on_ui_thread()` says where the caller is. The
  spec (background_demo) proves each half from outside: the click returns
  before the work is done, the timer label keeps ticking while it runs, and
  the finished label reads `work_ui=0 done_ui=1`. Under `AETHER_UI_HEADLESS`
  on GTK4, Win32 and AppKit there is no loop to post to, so completions
  stay on `worker.drain()`; UIKit's headless run services the main queue and
  installs either way.

### Fixed

- **GTK4: a menu item after a separator ran another item's closure.** Action
  names were numbered per section (`aeui.m<h>.i<idx>`), so the first item
  after a separator reused the menu's first name and one silently replaced
  the other. Names now count per menu. The driver could not see it (it
  activates by label), so `POST /menu/{h}/native_activate?label=` fires an
  item through the toolkit's own binding, as a click does; `spec_menu` uses
  it on both sides of a separator.
- **The driver decodes query strings.** `/menu/{h}/activate?label=` and
  `/state/{id}/set?v=` passed values through raw, so "Zoom +" or "Actual
  Size" could not be activated; every string parameter now goes through one
  decoder, and a key matches only after `?` or `&`.
- **Builds on GTK 4.6 / GLib 2.72 (Ubuntu 22.04).** Three ≥4.8 APIs are
  guarded: app flags, picture fill (below 4.8, cover and original apply and
  report as contain) and a check button's custom child (below 4.8 it keeps
  its native face). Nothing changes on GTK ≥4.8.

- **`widget_shortcut` and `on_key` fire while a DESCENDANT has focus**, as
  they promised. They compared `focused_widget()` (the nearest registered
  widget at the focus, i.e. the child) with the scope, so a container scope
  never fired. The ancestor walk uses `aether_ui_widget_parent_impl`, which on
  Win32 and UIKit now also answers the nearest registered ancestor rather
  than the raw parent.
- **`Primary` is the platform's accelerator key: ⌘ on macOS/iOS, Ctrl on
  GTK4/Win32**, as GTK's `<Primary>`. AppKit mapped it to Control, GTK4's
  `Primary+Z` registered a bare `z`, and Win32/UIKit did not know it.
  `enable_undo_shortcuts()` registers `Primary+Z`/`Primary+Shift+Z`, so undo
  is ⌘Z on a Mac, not ⌃Z. `Ctrl` still means the Control key everywhere.
  Menus display `Primary` resolved.
- **A command's menu item follows a keymap rebind.** `menu_item_command`
  showed the accel given to `command()` forever, and that key kept firing
  after `keymap_bind` moved it. Once a keymap is attached it owns its
  commands' keys: the menu shows the key bound now, a key bound after attach
  is live at once, and the command's own accel goes inert.

- **win32: an editor-sized app takes real mouse input the way GTK4 does.**
  Driven with physical clicks and the wheel (not the driver), the ae3d
  editor was close to unusable on Windows; each of these was measured:
  - *Clicks on containers.* A click on a clickable row (a stack with
    `on_click`) reached the label under the pointer and stopped there, so
    choosing an object in a hierarchy did nothing. A press now goes to the
    nearest ancestor that takes clicks (stopping at a scroll view), fires
    on release over the same target, and a double click reaches
    `on_double_click`. The search starts at the deepest window under the
    pointer, so a label's own `on_click` (a panel's fold caret) is found
    too: a label is transparent to the mouse and its press arrives at its
    parent.
  - *Rounded buttons missed clicks.* A corner radius set before the first
    layout cut the button's region to its 0x0 size of the moment (Rotate's
    region was `[0,0,66,10]`), and the region was never recut, so most of a
    rounded button ignored the mouse. The region is now recut on every
    resize.
  - *Values arrived empty.* Toggle, slider and picker closures were called
    with no argument (`|on: int|`, `|value: float|`, `|index: int|` read a
    stale register), so unticking "visible" left the object drawn and a
    dragged slider could report a value it never had. They now receive the
    state, value and index, as on GTK4, from real input and the driver.
  - *The wheel changed values and went to the wrong place.* A trackbar or a
    closed combo box under the pointer took the wheel as a new value, so
    scrolling a panel moved its sliders; the wheel now passes them to the
    panel. And the wheel went to the focused window, so after a click in a
    3D view every notch over the inspector zoomed the view: it is now
    routed to the window under the pointer before dispatch.
  - *Scroll views asked for their current height.* A scroll view measured
    as its rect, so once laid out as tall as its document it kept asking
    for that height and its column overflowed the window, the last rows
    unreachable. It now measures as its document's width and no height of
    its own, as GTK4's scrolled window does.
  - *Timers ran at 32 Hz.* `SetTimer` rounds to the 15.6 ms system tick, so
    a 16 ms frame timer fired every 31 ms and the editor drew at 30 fps.
    Timers now run on a high-resolution waitable timer thread that posts to
    the UI thread; the editor draws at 62 fps.

- **win32: a live light/dark switch reaches every control.** When Windows
  switched between light and dark with an app open, the grounds and the
  text followed but every native control kept the theme it was given at
  creation -- dark push buttons, check boxes, sliders and scrollbars on a
  white window. Each themed control now records its theme family, and
  the switch re-themes all of them (the combo box's drop-down list with
  its combo), sets the menus' app mode both ways, and repaints the tree.
  The driver's `POST /appearance` takes the same path on the UI thread;
  it used to run only the app's callback, from the HTTP thread, so a spec
  could not see what a user saw. A light field is now framed by the same
  painter as a dark one -- a light hairline, the accent while focused --
  where it relied on the system's client edge, which did not survive the
  switch (the fields came back with no edge) and had no accent focus.

- **win32: a grid sizes its rows and columns to what is in them.** The
  grid dealt the window out evenly -- every column the same width, every
  row the same height, every child stretched to its cell -- so the grid
  example's login form in a 220px window had 50px-tall single-line
  fields and a label column half the window wide, and scrollbg_demo's
  "content smaller than the viewport" filled it. Each column is now as
  wide as its widest child and each row as tall as its tallest, as
  GtkGrid and NSGridView size them; a spanning child that does not fit
  widens the last track it spans. A child fills its column's width and
  sits at its own height, centred in its row, so a label lines up with
  the field beside it. The layout and the grid's natural size come from
  one computation, so a grid is laid out at the size it reports. The
  grid's own header comment already said rows sized to their tallest
  child; the code now does.

- **Enter opens the selected row.** In a listbox (and the tables and trees
  built on it) the arrows moved the selection, but a keyboard user could
  not then act on it: the row's activation -- `on_row_double_click` --
  took a double-click. Enter (and keypad Enter) on the list now fires it
  with the selected row's index, as Enter does in a list view on every
  desktop. Only while the focus is in the list, so an Enter elsewhere is
  untouched. listbox_demo shows the activation and its spec drives it.

- **The toolkit links against Aether 0.708 and later.** All four backends
  read a gradient's stops through `floatarr_get_unchecked`, declared
  `extern` here; Aether 0.708 made it `static inline`
  (`aether_arr_inline.h`, aether#2169) and stopped exporting it, so every
  program that links the toolkit failed with `undefined reference to
  floatarr_get_unchecked` -- ae3d's editor on Windows among them. The
  stops are read with `floatarr_get_raw`, the checked accessor the same
  backends already use for paint clip rects, which std.floatarr exports
  on every release: a gradient has a handful of stops, the bounds check
  costs nothing, and the toolkit links against old and new runtimes
  alike without depending on where the inline header sits on the include
  path. The win32 runtime harness no longer stubs the unchecked
  accessor, so a backend that calls it again fails to link the harness
  first. (#198)

- **win32: a tab strip is one tab stop, and the arrows walk it.** Each
  strip button was a tab stop of its own and the arrows did nothing, so a
  keyboard user tabbed along the strip instead of from the strip into the
  page, and changed tabs by landing on each one. The strip is one stop, on
  the selected tab; Left and Right move along it and select as they go
  (wrapping at the ends), Home and End go to the ends -- what the Windows
  tab control does. GTK4 and AppKit already had it from their native tab
  widgets. The driver's arrow keys now go on to the focused control after
  the window's key handler, as a real key goes on through the dialog
  manager: they stopped at the window handler, so nothing a control does
  with the keyboard itself could be driven.

- **A list is one tab stop, not one per row.** Every row was reachable by
  Tab, so a keyboard user leaving a list of 200 rows pressed Tab 200
  times. One row carries the stop and the arrows move within the list --
  what a list view does on every desktop, and what the ARIA pattern calls
  a roving tabindex. The stop rides the selection, so Tab leaves the list
  from the row the user was on and Shift+Tab comes back to it rather than
  to the top. The arrow, Home and End keys already moved the selection;
  this is what makes getting in and out of the list bearable. All four
  backends, since it is the composed listbox in the DSL (tables and
  trees are built on it).

### Fixed

- **win32: a keyboard user can see where they are.** A styled or flat
  button is painted by this backend rather than by the theme, and it drew
  its face and its caption and nothing else -- so tabbing through a
  skinned app, or through a tree's disclosures (flat buttons), moved a
  focus nobody could see. Such a button now wears a ring of the system
  accent inside its edge, as a focused field does, and follows the
  platform's rule: nothing until someone navigates by keyboard. That rule
  is tracked here rather than read back from the control, because
  `WM_CHANGEUISTATE`'s broadcast does not reach a control nested under
  this backend's own container windows -- measured: a focused button
  still answered `WM_QUERYUISTATE` with `UISF_HIDEFOCUS` after its window
  had cleared it, so the ring would never have shown at all. The driver's
  Tab raises the cues as a real Tab does, or a spec could never see what
  a keyboard user sees.

### Added

- **A native view: an engine presents into a panel.** `native_view(w, h)`
  is a panel the toolkit lays out and never paints into, whose platform
  handle the app is given -- a child `HWND` on win32 today, for a Vulkan
  surface (`VK_KHR_win32_surface`) or a D3D swap chain, with the
  toolkit's own menus, inspectors and gizmo canvas around and over it.
  Where `gpuview` hands back a GL context the toolkit owns and presents
  for you, this hands back the window and gets out of the way, which is
  what an engine holding its own device, queue and swapchain needs:
  ae3d's editor on Windows was rendering into a framebuffer of its own,
  reading it back and blitting it into a canvas -- 41 fps for a scene its
  own window runs at 140. `native_view_available()` is asked first as
  `gpuview_available()` is (win32 answers 1, the others 0 and say in
  #193 what a real one takes there), `native_view_kind()` names the
  handle, and the realize hook is where a swapchain is made -- there is
  no window to present into until the layout has placed one. The panel
  wears the app's ground until the handle is taken and is untouched
  after: a frame of ours between an engine's would be a flash. Called a
  view, not a surface, because "surface" is already this toolkit's word
  for a scope an app opens (window / render_to / record). (#193)

### Added

- **A tree's disclosure is the platform's own chevron.** It was a button
  captioned "▸" / "▾", and a text glyph renders at whatever size the
  face gives it -- Segoe UI draws U+25B8 as a five-pixel speck on the
  baseline, and on Apple platforms those characters take emoji
  presentation. `style_disclosure(handle, expanded)` (ABI
  `aether_ui_button_set_disclosure`) asks each backend for its own: GTK4
  the `pan-end` / `pan-down` symbolic icon, AppKit and UIKit the
  `chevron.right` / `chevron.down` symbol, Win32 an antialiased chevron at
  the row's size in the row's ink. The caption is left as it was -- it is
  what the driver and a screen reader read -- and the backends that cover
  it (GTK4 replaces the label, UIKit the title) keep it for both. (#188)

### Fixed

- **win32: a canvas sits on the ground, not in a white box.** The canvas
  washed white before replaying its commands, so on a dark theme every
  icon, every plot and every drawing was a white rectangle on the dark
  panel -- where GTK4's drawing area is transparent to its parent. The
  wash is now the ground the canvas sits on: its own where the sheet gave
  it one, else the one behind it. A pixel read and a PNG keep their
  documented white backdrop, which the colour probes classify against.
  The canvas also answers `WM_PRINTCLIENT`, so the driver's off-screen
  capture shows it (every canvas was blank in a headless capture).
- **win32: a paragraph wraps, and an anchored label is anchored.** A
  wrapping label measured as one line whatever its width, so a paragraph
  was cut after its first line; it is as tall as its lines at the width
  it wraps at (the one it was given, else the one it has, with the stack
  going round again once it has one). A label anchored middle or end kept
  its natural width, and at its natural width a centred label has nothing
  to be centred in -- it read as left; it takes the stack's width, as
  GTK4's box gives a label its width and `xalign` places the text in it.

### Fixed

- **GTK4: a container's geometry includes its edge insets, as on the
  other backends.** GTK reports a widget's size as its content box, which
  excludes the CSS padding `edge_insets` becomes, so a 640-wide window's
  root with the standard gutter read 616 through `on_layout`, `width()`
  and the driver, and 640 on win32 and AppKit -- an app mapping pointer
  coordinates through that box got a different box per platform. The
  insets are added back in every read; split_demo carries the gutter and
  its spec (root's `on_layout` equals the window's width) is the guard.
  (#185)

### Changed

- **The showcase examples wear the window gutter.** `content_inset(root)`
  -- the standard 12px inset, opt-in by design because a container's
  geometry is a contract apps read -- was called by none of the 88
  examples, so every one of them showed its first label's pixels touching
  the window's frame, and a newcomer copying an example shipped that
  look. The app-like examples (form, picker, styled, testable, the list,
  table, tree, tabs, navstack, states, bindings, undo and disclosure
  demos) call it, the README's first example shows the line and says why
  it is a line rather than a default. Unchanged: the canvas demos, the
  calculator (which already carries a `margin`), and split_demo, whose
  spec reads the root's `on_layout` geometry -- the very contract the
  inset is opt-in for (GTK4 reports a widget's size without its CSS
  padding, so the root reported 616 for a 640 window). (#183)

### Changed

- **A tree indents by a margin, 16px a level, rather than a run of
  spaces.** Spaces measure differently in every face (a serif skin
  indented less than a monospace one, a proportional one unevenly); the
  margin on the row's first cell is what the lists on every desktop do.

### Fixed

- **win32: a held stack paints without being prodded, and the picker is
  one row tall.** A stack under a redraw hold (a layout still owed) raises
  no `WM_PAINT`, so the wake that lands the flush was the only thing that
  made it paint -- and that wake was posted to the stack's own root, which
  before the app window exists is the widget holder, whose proc dropped
  it: an app left alone after a rebuild sat unpainted until the pointer
  crossed it, and the driver captured a blank window. The wake goes to
  the app window (the holder flushes too, for a tree built before there
  is one) and a screenshot settles the layout first, as every geometry
  read does. A combo box's window height is the height of its OPEN list,
  so the picker takes its closed height in the flow and is given the list
  room in its window, as a dialog does: the row after a picker sat 180px
  lower than it should. The box and its list wear the dark theme on a
  dark system; the picker was the one control left light.
- **win32: the driver's screenshot is the tree as laid out, on screen or
  not.** The capture paints what is still owed (`WM_PAINT` comes only once
  the queue holds nothing else, and the request lands in the middle of
  whatever burst it arrived in) and waits for the compositor's frame
  before reading the screen, so a capture taken right after a change no
  longer shows the frame before it. The `PrintWindow` path renders the
  client only, as the screen path reads: it rendered the whole window at
  the origin, and a capture that took it had the title bar across its top
  and lost its bottom rows -- which path a capture took depended on
  whether some other window covered a corner. A window that is not on
  screen (headless, every CI run) is drawn widget by widget over the
  system's ground: it was black, because `IsWindowVisible` is false of
  everything under a top-level that is not shown and `PrintWindow`
  "succeeds" on such a window and paints black. The print goes as
  `WM_PRINT`, so the erase, the frame and the content all reach the DC;
  a rule prints, and a field's edge prints as it paints on screen. A
  headless capture and an on-screen one of the same app are now pixel
  for pixel the same.
- **win32: a text area shows its hint.** `textarea("Type your notes
  here...")` showed nothing on Windows: the cue banner it was given is
  single-line only (`EM_SETCUEBANNER` accepts it on a multi-line edit and
  draws nothing). The hint is drawn by the field painter while the text
  is empty, where the first line of typing goes, in the control's font,
  halfway between the ground and the ink -- the grey the cue banner on a
  field wears -- as GTK4 (an overlay label) and AppKit (`drawRect:`)
  already did; it prints into the driver's capture too.
- **win32: a split view shows its sash, and a wrap is as tall as its
  rows.** The band between a split view's panes was laid out and could
  be dragged but was never painted and never changed the cursor: nothing
  told the user there was a sash. It shows as a hairline down the middle
  of the band, a shade off the ground (GTK4's paned separator, AppKit's
  thin divider), and the pointer over it -- or dragging it -- is the
  resize cursor. A wrap measured as its current rect, 0 tall until laid
  out, and nothing ever gave it a height: its chips were placed and
  clipped away, and a Windows user saw none of them. It measures as its
  flow at the width it has (height for width), one row before it has a
  width, and a flow that needs another height than it was given sends
  its parent round once more. The driver's off-screen capture clips a
  widget to its ancestors, as the screen does.

- **win32: a skin reaches everything.** A container whose ground changed
  repaints with everything in it that paints the ground behind itself (a
  caption, a spacer, a rule, a flat button): a skin switched from dark to
  light left every divider a dark band across the new ground. A button
  with no face of its own wears the skin rather than the system theme --
  a chip a step off the ground it sits on, with a hairline -- and a text
  colour on a button is honoured (the themed button ignored
  `WM_CTLCOLORBTN`'s, so a skin's button colour reached nothing). The CSS
  generic families a sheet names (`serif`, `sans-serif`, `monospace`,
  `cursive`, `system-ui`) are the faces Windows has for them; GDI, asked
  for a face called "serif", fell back to the default sans.

### Fixed

- **win32 menus are dark on a dark system.** A dark app popped light
  menus: the drop-downs and context menus the theme draws only render
  dark for an app that has told uxtheme it allows dark mode
  (`SetPreferredAppMode(AllowDark)` + `FlushMenuThemes`, what every Win32
  app with a dark mode calls, looked up by ordinal and skipped where the
  export is missing), and the menu bar is painted by the window manager
  in the classic light colours whatever the app says -- it is painted here
  now, on the `WM_UAHDRAWMENU` / `WM_UAHDRAWMENUITEM` messages the manager
  sends before it draws the bar and each item (the ground, the item hot or
  open a step toward the text), the way Notepad, Notepad++ and Explorer++
  paint theirs, with the light line under the bar covered after each
  non-client paint. Light systems keep the system's own bar and menus.
- **win32 modals and toasts are visible.** The compositor draws a layered
  child above every non-layered sibling whatever the Z order says, and the
  app's root stack repaints over a plain sibling whenever it repaints: a
  modal's card under the layered scrim was dimmed out of sight with the
  rest of the app, and a toast, a plain label over the root stack, was
  painted over by it -- on screen, not only in captures. Every overlay's
  content is a layered window at full alpha now (layered siblings compose
  in Z order), owed until the window shows like any other alpha.
- **win32 modal cards and toasts look like cards.** What GTK4's
  `.aui-overlay-card` and `.aui-toast` give them: a ground lifted a step
  from the window's, a hairline frame, rounded corners (`SetWindowRgn`),
  and padding (20px for a card, 10/18 for a toast). `measure_subtree`
  counts a stack's own padding, so a padded card is measured at its size
  rather than squeezing its label into wrapping.

### Added

- **win32 tabs look like tabs.** The strip's buttons were push buttons,
  the selected one bold; they are flat captions now, the selected one
  bold with a two-pixel accent underline, as a tab strip reads on every
  desktop. A driver click on a strip button selects its tab (it used to
  invoke an `on_click` the button never had), as its `BN_CLICKED` does.
- **`flat()` / `style_flat(handle)`: a button with no frame and no face of
  its own until the pointer is over it** -- a toolbar's icon buttons, a
  tree's disclosure chevron, an inline action next to a field. One ABI
  entry point on all four backends (`aether_ui_button_set_flat`): GTK4
  drops the frame (`gtk_button_set_has_frame`), AppKit the bezel
  (`setBordered:NO`, the border shown only while the pointer is inside),
  Win32 paints only the caption on the ground with a tint under the
  pointer and a deeper one while pressed, UIKit's system button is flat
  already. The tree's disclosure control is a flat chevron now rather than
  a push button.
- **win32's styled buttons follow the theme.** A button given only a
  corner radius or a border painted the light system face on the dark
  theme's ground, with black text; the face is the dark theme's on a dark
  system now, and the caption is legible on whatever the face is (white on
  a green Submit, dark on a light chip).

### Fixed

- **A form section's children go into the section, on win32 and UIKit.**
  The DSL's `section()` returns handle + 1 as the box its children go
  into, the inner container GTK4 and AppKit register right after the
  frame; those two backends registered the TITLE right after the section,
  so every field and toggle of a section was parented to a label and
  absent from the window. The inner box is registered first now.
- **win32 treats forms, sections and navstacks as the stacks they are.**
  Every "is this a stack" test named the three plain kinds, so a form
  measured as nothing (its parent read a 0x0 window), requested no layout
  and did not show. One predicate, `w32_is_stack`, at every site;
  `measure_subtree` goes by orientation rather than kind.
- **win32 paints `style_bg_gradient`.** The gradient was stored and never
  drawn. A container's erase paints it (`GradientFill`), and a label, a
  spacer or a rule inside paints the slice of it under itself
  (`w32_erase_ground`, `WM_CTLCOLOR` with a hollow brush), so a caption on
  a gradient header reads as text over the header.
- **win32 zstack: the last child is on top, and margins hold.** add_child
  pushes every new child to the bottom of the Z order (right for a row or
  a column), so in a zstack the label added after the panel was under it
  and the two painted over each other in whichever order Windows chose.
  Children are raised in creation order and clip their lower siblings; a
  child's margins inset it (`margin_of` over a panel), as on GTK4's
  overlay. A label over a coloured panel takes the panel's ground
  (`w32_ground_owner` looks through a zstack's lower siblings), not the
  zstack's.
- **win32 `style_tooltip` no longer wipes the widget's text.** It freed
  the text cache, so every button with a tooltip reported `""` to the
  driver and to the a11y name fallback.
- **win32: a canvas grows with its window, and `on_resize` fires.**
  `canvas_create`'s width and height are the canvas's natural size on
  every backend (GTK4 expands the drawing area past its content size,
  AppKit holds the size at priority 150); win32 stored them as the pin
  `width()`/`height()`/`canvas_size` set, so a canvas created 80x80 stayed
  80x80 in a 700px window and `canvas_on_resize` never fired
  (`tests/resizecb_demo` failed on Windows for that reason). The natural
  size is the measure's answer now; a pin is still a pin.
- **win32: a picker's text is its selection, and a programmatic selection
  fires `on_change`.** The driver's `text` for a picker was always empty
  (a combo box has no window text to cache), so `tests/picker` failed on
  Windows; the selected item is cached after every change. `CB_SETCURSEL`
  sends no `CBN_SELCHANGE`, so `picker_set_selected` invokes the closure
  itself when the index changed, as GTK4, AppKit and UIKit do.
- **A selected list row is visible on every backend.** `.aui-row-selected`
  was painted by GTK4's stylesheet and, on AppKit, Win32 and UIKit, only
  reported to the driver: a listbox's selection could be read by a spec
  and not seen by a user. Each backend now paints its system's selection
  tint over the row's own ground -- Win32 the accent colour as a tint the
  labels stay legible on (`w32_selection_ground`, a quarter over white or
  a good third over the dark ground), AppKit
  `unemphasizedSelectedContentBackgroundColor`, UIKit
  `tertiarySystemFillColor` -- and takes it off when the class leaves.
- **win32 lays the containers above a changed stack out again.** A child
  added to a nested stack (a listbox's rows go into the `each` container
  inside the app's column) changes that stack's natural size, and the
  column has to place what follows it lower; the layout request stopped at
  the nested stack, the column kept the container at the height it had
  when empty, and 200 rows were drawn over the buttons under it.
  `w32_request_layout` now climbs to every container whose size can
  change, stopping after a scrollview or a stack pinned in height, the
  bounds `set_hidden`'s synchronous climb already used. rebuild_bench is
  unchanged (0.88-0.95s on screen, 0.63-0.67s headless).
- **win32 dark mode: fields and text areas wear a dark edge, the accent
  colour while focused.** The dark theme class darkens an EDIT and what it
  draws inside, but the sunken client edge around it is the system's and
  stayed a white two-pixel line on the dark ground. Every field and text
  area now paints its own edge (`styled_field_proc`, installed at
  creation): a sheet border at the width and colour asked for; otherwise,
  on a dark system, the dark frame Explorer's fields wear, in the user's
  accent colour while the field has the focus, as a Windows 11 text box
  does; otherwise the system's own. The progress bar's fill is the user's
  accent colour too (`w32_accent_color`, from DWM), not a hard-coded blue.
- **win32's natural sizes and paddings follow the monitor's DPI (#171).**
  The measure's defaults for a control with no size of its own (a field
  140x26, a progress bar 140x16, a text area 200x80, a button's 24/10 of
  padding, a checkbox's box) were 96-DPI numbers used as pixels, so on a
  150% monitor they were two thirds of themselves around a font that had
  grown. `w32_px` scales them at the window's DPI, and a DPI change lays
  the tree out again through `w32_refont_tree`.
- **win32 sets its controls in the system UI font at the monitor's DPI.**
  Every control was set in `DEFAULT_GUI_FONT`, the stock object that still
  answers "MS Shell Dlg" (Tahoma at 8 points), while the message font every
  Windows app has drawn its controls in since Vista is what
  `NONCLIENTMETRICS` carries (Segoe UI at 9 points, or the user's choice).
  A stock font also never scales, and the backend declares itself
  per-monitor DPI aware, so on a 150% monitor every label drew at 96-DPI
  size. `w32_ui_font_for_dpi` answers `SystemParametersInfoForDpi`'s
  message font, cached per DPI; every `WM_SETFONT`, the tab strip's bold
  base, a custom `font_size` (points, at the window's DPI) and the vg
  metrics face go through it, and `WM_DPICHANGED` re-fonts every widget
  under the window and lays the stacks out again.
- **win32: `opacity(v)` on a child widget fades it, tweened when a
  transition was declared.** The ABI's `aether_ui_set_opacity` was
  top-level-only on win32, so a widget styled `{ opacity(0.25) }` in a
  build block stayed opaque while GTK4 and AppKit faded it; `style_opacity`
  (the CSS path) already used a layered child window. Both now share one
  path. A child given `WS_EX_LAYERED` before its top-level has been shown
  never paints, so the alpha is owed until the window shows
  (`WM_WINDOWPOSCHANGED` / `SWP_SHOWWINDOW`); and a transition
  declaration makes the widget layered at full alpha up front, since the
  switch to a layered window, not the alpha, is what cost the first frames
  of a tween. Measured on screen: a `{ opacity(0.25) }` label reads 38.9
  mean brightness against 60.3 opaque; a 1200ms ease-out goes 59.9 → 46.1
  → 36.1; the spring overshoots at ~300ms. `tests/win32/win32_runtime_test.c`
  covers the owed alpha.
- **win32 `/screenshot` reads the composed frame from the screen** when the
  window is on screen and unobscured (raised without activation first),
  and falls back to `PrintWindow(PW_RENDERFULLCONTENT)` otherwise -- the
  headless case, and still frames. PrintWindow, mid-tween of a layered
  child, now and then returns a frame without the child, which is what made
  the easing tests unreadable on Windows.
- **The transition curve tests measure contrast, not "ink".** 255 −
  brightness assumes dark text on a light ground; under a dark system
  theme a fade raised it and the tests read "no fade". Mean distance from
  the ground (the frame's median) falls in either theme. Single-frame
  capture holes are filtered (median of three) and the start value is the
  middle of three captures. Both tests pass on win32 now; TODO.md's
  "win32 child-widget opacity" is closed with the measurements.

### Added

- **An iOS simulator leg in CI (#22):** `ae build --target=<arch>-ios-simulator
  --emit=staticlib` compiles the Aether runtime for the simulator
  (`tests/ios/runtime_seed.ae`), `listbox_demo`'s portable C is linked
  against it with the UIKit backend and the driver, the binary goes into a
  bundle (`tests/ios/Info.plist`) and a booted iPhone simulator, and
  `tests/listbox_demo`'s spec runs against it over the same driver port
  every other backend answers (ci.sh Phase 1e2). The first time an
  aether-ui app has run on iOS, and the acceptance #22 set out.
- **UIKit answers the whole AetherUIDriver:** the backend's driver table
  had the canvas pixel routes and four scalar reads. It now has what the
  AppKit and Win32 tables have -- text, visibility, parent, children,
  rect, enabled, classes, focus, hover/pressed readback, screenshot -- and
  `dispatch_action` for click, set_text, toggle, set_value, set_state,
  focus, key, split, tabs, context menu, pick, hover/press/release, the
  canvas events and shutdown. Every request is serviced on the main thread
  (`run_on_ui_thread`): UIKit, like GTK4, does not tolerate reads of its
  view tree from another thread, and the simulator's first `/widgets`
  died in `-[__NSArrayM objectAtIndex:]` on the HTTP thread. What iOS has
  no counterpart for (window resize, menu bar, tray) answers 404.

### Fixed

- **UIKit retires what it removes.** `clear_children`, `remove_child`,
  `set_child` and `navstack_pop` took views out of the tree and left them
  in the widget registry: alive for the life of the process (the array is
  strong), listed by the driver with their stale text and parent -- the
  simulator leg's first spec run found the rows of a rebuild that was gone
  and clicked those -- and their closure boxes never given back. A rebuild
  clears and repopulates, so all three grew with every rebuild. Retired
  views now leave the registry, and the boxes their helpers hold are
  released on the next turn of the main queue (a closure retiring its own
  widget is on the stack when this runs; the main queue is the graveyard
  win32 drains from its run loop, #145). `AeuiClosureHolder` is the
  protocol every closure-holding helper adopts so one walk finds them all.
- **UIKit `picker_set_selected` fires the change callback**, as on GTK4 and
  AppKit, and `on_click` keeps its closure addressable by handle so a
  driver click on a plain container (a listbox row) fires what a tap would.
- **UIKit `set_focusable` works on a stack.** `UIView` answers NO to
  `canBecomeFirstResponder` and has no setter, so a container could never
  take focus and a listbox's rows never owned it: Down, Up, Home and End
  did nothing on iOS. `AeuiStackView` answers from a flag `set_focusable`
  sets, as AppKit's `AetherStackView` does, and a focused stack delivers
  hardware-keyboard presses (`pressesBegan:`) to the window's key handler
  with the desktop backends' key names.

### Changed

- **win32 holds a stack's painting while a rebuild attaches into it
  (#160):** a stack owed a layout (`w32_request_layout`) is a stack in
  the middle of a batch, and every child attached into a visible tree had
  the window manager recompute the siblings' visible regions and
  invalidate -- quadratic in the rows under one column, and 611ms of a
  400-row table rebuild's 1 046ms on screen. `WM_SETREDRAW`, Win32's own
  batch switch, is now sent at the request and lifted at the flush before
  the layout passes, with one `RedrawWindow` of the stack and its children
  on release: `benchmarks/rebuild_bench.ae` 1.15s -> 0.88s on screen on
  the same box, headless unchanged. The first attempt (#150, reverted in
  #152) read the `WS_VISIBLE` bit `DefWindowProc` clears for the hold as
  the widget's own visibility and laid a held column out as hidden; every
  reader of that bit -- measuring, layout, `set_hidden`, the overlay
  promotion, focus traversal, the picker, the driver's `visible` -- now
  goes through `w32_own_visible`, which knows about the hold, and
  `set_hidden` lifts a hold before it compares or changes the bit, so the
  hold never outlives the bit's meaning.

### Fixed

- **UIKit `on_layout` no longer leaks an observer per call, and no longer
  leaves a layer to deallocate with that observer still registered
  (#144):** every vstack/hstack is now an `AeuiStackView`, a `UIStackView`
  subclass whose `layoutSubviews` fires the stack's `on_layout` hooks on a
  size change, the signal UIKit itself sends when an allocation is
  recomputed. The hooks are an array the stack owns, so they go with it.
  This replaces a KVO on the layer's `bounds` that could not be owned by
  the view (an observed layer must lose its observers before it
  deallocates, which a helper released by the view's own teardown cannot
  promise) and so was parked for the life of the app, which leaked one
  observer per `on_layout` and, when such a stack was retired by a rebuild
  or a navstack pop, still hit the KVO ordering error. The parked-helper
  array is gone with it: nothing in that backend is parked any more.
  `on_layout` on a widget that is not a stack does nothing, the contract
  on every backend (`ui/module.ae`, and GTK4 returns the same way).
  Checked by CI's Phase 1e (compile and link against the UIKit
  frameworks); there is still no iOS runtime leg (#22).

- **The docs said a win32 splitview's divider cannot be dragged. It can, and
  has been able to for some time:** `stack_wnd_proc` captures the mouse on a
  press in the 6px divider band and relays out on every move, through the
  same clamp that honours `set_min_width`. Measured with a real pointer drag
  on `split_demo`: an 80px drag moved the first pane from 320 to 403 px.
  `splitview`'s doc comment, `set_min_width`'s, and the README's widget table
  and min-size section now say so.

### Changed

- **`table_filter_text` / `table_filter_clear` release the previous needle
  with `string.release` (#126):** the `CRITICAL` comment that taught
  "release the FIELD, not a local copy of it" described aether#1977, where
  a release through a local read out of a struct field was silently
  dropped. That has been fixed since aether 0.666 (either form frees, and
  the pinned compiler is 0.684.0), so the note is now historical and the
  plain intrinsic replaces the `string.string_release` spelling that was
  chosen to dodge the identifier gate. No functional change; the comment
  was teaching a rule that stopped being true.

- **win32 follows the system's dark mode for the ground it paints.** GTK4 and
  AppKit hand an app the system's look, and on a dark system that look is
  dark; the classic Win32 controls have no dark look of their own, so an app
  here drew a white client under the dark title bar it already had. A widget
  with no ground of its own, and none above it, now sits on Explorer's dark
  window colour when the system is dark (the system window colour when it is
  light): stacks, the app window, labels and captions (with legible text),
  fields (dark, the common-dialog dark theme for the border), checkboxes,
  sliders and scrollbars. The driver's `/appearance?dark=` override steers
  it too, and a theme flip at run time repaints. The registry read behind
  `is_dark_mode` is cached, since it is now asked on every erase: read per
  question, a small form's first paint took seconds. A textarea takes
  Explorer's dark theme so its scrollbar is dark as well, and a progress bar
  on a dark system is unthemed and coloured — the themed track stays light and
  ignores `PBM_SETBKCOLOR`. Push buttons keep the light themed face: the dark
  button theme needs an undocumented uxtheme switch, tried and found to change
  nothing here, so it is not used.

### Fixed

- **win32 dividers were one pixel wide.** `divider_create` pinned
  `pref_width = 1` as the rule's thickness, and the layout reads a pref on
  the cross axis as the app's own choice of size, so every rule in a vstack
  came out as a dot at the left margin. The thickness is the intrinsic
  measure now, the rule stretches across its stack, and it draws vertically
  when an hstack makes it taller than wide.

### Changed

- **win32 draws Common Controls version 6.** Themed controls — the button,
  edit, checkbox, slider, progress bar and scrollbar every Windows app since
  XP draws — are opted into by a manifest, and a process without one gets
  version 5: the Windows-95 chrome, flat grey buttons with a black bevel.
  This backend had no manifest (the build is a plain gcc link with no
  resource step), so that is what every app here has been drawing, and cue
  banners (`EM_SETCUEBANNER`, the placeholder in an empty field) do not exist
  in version 5 at all. The opt-in is now made at run time, before the first
  control: an activation context over the manifest shell32.dll carries as its
  resource 124, activated on the UI thread. Two version-6 behaviours had to be
  met: a progress bar starts over on `WM_STYLECHANGED`, so `add_child` no
  longer rewrites a style that is not changing; and it animates toward a
  higher position, so a position is set from one above and straight down.

### Fixed

- **win32: the driver's screenshot drew every label twice, and the second
  copy read as slivers of text between rows (#151).** The hook takes
  `PrintWindow(PW_RENDERFULLCONTENT)` and then asked every registered widget
  to render itself again over it through `WM_PRINTCLIENT` — right for a
  window that never mapped (headless: nothing is composited, so that pass is
  the whole picture), wrong for one on screen, where a STATIC's print lands a
  few pixels off its on-screen baseline and its glyph bottoms showed in the
  gap under each row. The screen itself was clean the whole time
  (`PrintWindow` of the same window at the same moment). The per-widget pass
  now runs only when the window is not mapped, and skips dead registry slots
  (Windows reuses HWND values). #153's `SWP_NOCOPYBITS` on layout moves and
  the ground erase after a coalesced layout stay as the defensive measures
  they are; they were not what the slivers came from.

- **win32 labels sat in grey boxes on a white ground.** With no ground set
  anywhere above a STATIC or a BUTTON caption, `WM_CTLCOLORSTATIC` fell to
  `DefWindowProc`, which answers the dialog grey (`COLOR_3DFACE`), while
  every container class here erases with the window colour: each table cell
  and caption was a grey rectangle on white, where GTK4 and AppKit paint
  nothing behind a label. Those controls now answer with the window colour.

### Changed

- **win32 lays a stack out once per rebuild, not once per child.**
  `stack_do_layout` measures every child recursively and moves each one, and
  it ran on every `add_child`, `remove_child` and `clear_children`, so a list
  that rebuilds n rows laid its column out n times, each pass over every row
  placed so far. A 400-row three-column table took 3.5s to rebuild headless
  and 5.7s with the window on screen. The per-child paths now only mark the
  stack; the marked stacks are laid out once, in the run loop before the next
  message is dispatched (a request posts a wake-up so a timer-driven rebuild
  lands without waiting for an event), before any geometry is read
  (`get_width`/`get_height`, the driver's rect hook, which hops from the HTTP
  thread to the UI thread), after every driver action, and before the window
  is first shown. Same table: **0.58s headless, 1.15s on screen** — 6x and
  5x. Geometry read through the driver is identical to before, and the win32
  driver-spec catalogue passes natively against it. (#150 also held painting
  with `WM_SETREDRAW` across a rebuild, which took the on-screen figure to
  0.73s; that came out the same day: `DefWindowProc` implements the hold by
  clearing `WS_VISIBLE`, which this backend reads as the widget's own
  visibility, so the held column was laid out by its parent as absent and
  the table body vanished on the next resize.)

### Added

- **`set_min_width` / `set_min_height`: a size floor, so a panel can be the
  right width AND draggable.** `set_width` states a size exactly, and an exact
  size is not something a splitview divider drag can move, so a side panel was
  either usable or resizable and never both. A floor opens the panel at the
  width an inspector needs, leaves a drag outward free, and stops a drag inward
  rather than letting the panel collapse to nothing. Implemented as a real
  minimum on each backend: a greater-than-or-equal constraint at priority 751
  on AppKit and UIKit, the size request without expand off on GTK4, and the
  measured size the layout pass floors at on win32, where the divider clamp
  reads it too. `min_width` and `min_height` were declared on the win32 widget
  and never used; they are what carries it there now.

- `get_min_width` / `get_min_height` read the floor as requested. Unlike
  `get_width`, which reads an allocation a windowless tree does not have, this
  answers before the first layout pass, which is what lets a headless spec see
  a floor at all. `tests/min_size` uses both halves: the requested floor on
  every backend, and the allocated size where the backend lays out a tree with
  no window.

- **The README documents the collection widgets, commands, undo and keymaps.**
  `listbox`, `table`, `tree`, `vlist`, `tabs` and `splitview` all existed and
  none appeared in it, so someone evaluating the toolkit could not tell they
  were there. The widgets table now lists them with what each backend actually
  uses, and there are worked sections for collections (including that selection
  survives an update), commands, undo with `undo_group`, and keymaps.

- `tests/docs_snippets` compiles and runs every snippet those sections show,
  and asserts the round-trips they claim. Prose cannot be tested, but a snippet
  can, and four of this repo's own comments turned out to be stale when
  checked (#119), so the examples are held to the same standard as the code.

### Fixed

- **A widget retired by a list rebuild gave back none of its closures, on any
  backend.** A row's `on_click`, `on_hover`, `on_change`, its context-menu
  items, each leaked its box and the Aether environment the closure captured,
  once per widget per rebuild, for as long as the app ran. GTK4 now names a
  destroy notify for every `g_signal_connect` user datum (#142), UIKit's target
  trampolines are owned by the widget they serve instead of a global array
  (#143), and win32's `w32_release_handle_state` gives back every closure slot
  and the context-menu items (#145). On win32 the free is deferred to the run
  loop: the widget is very often retired by the closure being given back (a
  Remove button clearing its own row), and that closure is still reading its
  environment. `tests/win32/win32_runtime_test.c` pins that a handler which
  clears its own container is not freed underneath itself.

- **gpuanim_demo wrote its label from inside the render callback, and with a
  window on screen that never settled.** A `set_text` in `on_render`
  invalidates the layout of the stack the viewport sits in, which redisplays
  the viewport, which runs `on_render` again; AppKit's layout-and-display pass
  never finished, so the run loop never got back to the 16ms timer and the
  label read "frames 433" with "animated" never reached (#145's macOS leg,
  after the bound below was widened). The callback now only counts; the timer
  writes the label. A render callback draws; it does not touch the widget tree.

- **The gpuanim spec called a viewport stalled on a slow display.** With a
  window on screen a render request marks the view dirty and the frame lands on
  the next display cycle, so frames are coalesced to the display's rate; the
  demo gave up after eight requests per wanted frame (1.5s), which a busy macOS
  runner's display could not meet, and the same build failed on one run and
  passed on the next (#142, #143, #145 all red on a one-file GTK4, UIKit or
  win32 change). The demo now keeps asking for twelve seconds before saying
  it stalled, the spec waits for that, and its failure message quotes the label
  so the number is in the log rather than on the runner.

- The `get_text` line in the accessors table said "get textfield value". It
  reads a textarea too, and a label reads back "" because no platform exposes a
  getter for one. The table now says both, and notes that none of these setters
  runs the widget's own `on_change`, with `tab_select` as the deliberate
  exception.

### Added

- **`keymap`: bindings as data** (`SWING_ENVY.md` C5). A shortcut declared with
  `shortcut("Ctrl+S") callback { ... }` bakes the key into the registration:
  nothing can enumerate it and nothing can move it, so a "customise shortcuts"
  panel could not be written at all. A keymap separates the two halves that
  were fused, `keymap_bind` maps a KEY to a command NAME and `keymap_register`
  maps a NAME to a command, so either can change without the other.

  Keymaps chain, so a platform or app keymap can ship defaults a user keymap
  overrides without copying them, and a child can redirect an inherited key by
  re-registering the name. `keymap_count` / `keymap_key_at` / `keymap_name_at`
  make the bindings enumerable, which is what a rebind UI needs to exist.
  `keymap_attach` registers a real accelerator per key that resolves through
  the keymap when pressed rather than at attach time, so rebinding an attached
  keymap works and an unbound key goes inert.

  Ordinary Aether over `std.list`: no backend surface, so it behaves
  identically on all four and needs no window to exercise. `keymap_free` gives
  a keymap's rows back; 200 built and freed add nothing to the leak count.

### Fixed

- **`get_text` returned "" for a textarea**, though `set_text` writes one
  happily. `set_text` is universal, it puts the string through the label, the
  textfield and the textarea setter, while the getter only ever looked at the
  textfield, so a caller who used the universal setter got nothing back and no
  hint why. It now recognises a textarea and reads it.

  Recognising one is less obvious than it looks: the backends disagree about
  which half IS the textarea. AppKit registers the scroll view as `"textarea"`
  and its inner view as `"textarea_inner"`; GTK4 reports the scrolled window as
  `"scrollview"` and the TEXT VIEW as `"textarea"`. So keying on this handle's
  kind works on AppKit and misses on GTK4, while keying on `handle + 1`
  misfires on any widget registered just before a textarea. What both agree on
  is the ABI, that the reader takes the outer handle, so the dispatch knows
  each backend's own spelling and confirms the ambiguous one.

  A label still reads back "", because no backend exposes a getter for one, and
  the comment says so rather than leaving it to be rediscovered.

### Added

- `tests/roundtrip` asserts that what you set is what you get, on whichever
  backend is running: text (ordinary, empty and non-ASCII), a toggle driven
  both ways, a slider at its minimum, maximum and a middle value, and every tab
  index. Text is read twice, which catches a getter handing back a buffer it
  then reuses. Four implementations of one ABI drift exactly here, and the
  drift stays invisible until someone runs the odd one out.

### Added

- `tests/no_echo` pins that a programmatic setter is not the user acting: an
  app writing into its own field must not have that write come back through its
  own `on_change`. That is what #129 fixed on Win32, where an edit control
  answered `SetWindowText` with `EN_CHANGE` exactly as it answers a keystroke,
  and it is the kind of parity gap only ever noticed on the backend that gets
  it wrong. `set_text`, `set_toggle` and `set_slider` are all covered, on
  whichever backend is running, along with the writes having actually taken
  effect so "no echo" cannot pass by doing nothing.

  `tab_select` is pinned as the deliberate exception: all four backends fire
  `on_tab_change` for a programmatic select and each says so in its own
  comment. The asymmetry with `set_toggle` is surprising enough that a test
  keeps a backend from drifting either way.

### Fixed

- **On GTK4 every programmatic setter came back as user input.** `set_text` on
  a field and on an area, `set_toggle` and `set_slider` all ran the app's own
  `on_change`, so an app writing into its own widgets fought itself. This is
  the property #129 fixed for Win32, and that PR's own text said this backend
  already had it; it did not, on all four setters. GTK emits the same signal
  whether the change came from the user or from the app, so the app's handler
  is now blocked for the duration of the write, matched by function and on the
  object the handler was connected to (the widget for the entry, toggle and
  scale; the buffer for the text view).

  `tests/no_echo` is what caught it, by asserting the property on whichever
  backend is running rather than on the one that happened to be reported.

### Fixed

- **A row's context menu leaked every time the list rebuilt.**
  `context_menu_item` boxes the app's callback and hands the pointer to the
  platform menu. AppKit releases the `NSMenu` with the view, but the box is
  ours and nothing gave it back, so a table with a per-row context menu leaked
  a box per row on every refresh, for as long as the app ran. The boxes are now
  released in `unregister_view_tree`, alongside every other per-handle payload,
  which is exactly the unbounded case that function's own comment names: "every
  list rebuild retires a row and takes its handle out of use forever". Measured
  over 200 rebuilds of 5 rows with 2 items each: 1999 leaks / 64 KB before,
  zero after.

### Added

- **`free_styles(sheet)` and `free_scheme(sc)`**: a sheet or colour scheme an
  app builds can now be given back. Neither had a release, so an app that
  BUILDS sheets, a theme editor regenerating one as a colour slider moves,
  leaked the sheet, its rule list and every rule in it on each rebuild.
  Measured over 600 rebuilds of both: 8486 leaks / 649 KB before, 154 after,
  which is the fixed baseline.

  Releasing the sheet that is CURRENTLY applied is refused and returns 0: the
  toolkit re-reads its rules on every re-theme, so freeing it would leave those
  reads on freed memory. Apply the replacement first, then release the old one,
  which is the order a theme swap wants anyway. A scheme is a generator,
  finished the moment `scheme_sheet()` returns, so it is always releasable.

  The strings a rule holds (its selector, its font family) came from the caller
  and are left alone: the toolkit never took ownership, and releasing a
  borrowed string is how a double free starts.

### Added

- **`undo_group(label) callback { ... }`**: every `undoable()` recorded inside
  collapses into ONE undo step carrying that label (`SWING_ENVY.md` C10). A
  drag that records an edit per pixel is one gesture to the user, and undo now
  agrees with them instead of making them press it thirty times.

  Only the outermost group collapses, so a helper that groups internally
  contributes one step to a caller's larger gesture rather than fragmenting it.
  A group of one keeps its edit and takes the label. A group of none records
  nothing, because a gesture that changed nothing should not cost an undo
  press, and getting that case right matters: measuring a group by stack length
  would have counted an existing redo tail as its own member and resurrected an
  edit the user had just undone. `undo_grouping()` reports whether a group is
  open.

### Fixed

- **A canvas app stopped answering its driver under `AETHER_UI_HEADLESS`**
  (#123). The flag promises the window "still exists and receives events (so
  the test server keeps working), but is never ordered onto the visible
  desktop". It did not hold: every canvas redraw still marked the layer dirty,
  and AppKit then ran a full `CALayer` display, `CABackingStoreUpdate` and a
  `CGDisplayList` replay through vImage colour conversion **on the main
  thread**, for a backing store nobody could ever see. An app redrawing an
  image on a timer spent its run loop in there, so requests timed out against a
  process that was still alive.

  Sampled on the issue's repro: 955 of 1607 main-thread samples inside
  `CA::Layer::display_if_needed`. Measured as throughput, a 16ms timer that
  redraws a 480x320 image manages 15 ticks in 2 seconds before the fix and 114
  after.

  Every path that dirties a canvas or gpuview now goes through one gated
  helper. Gating `canvas_redraw` alone was not enough, which the measurement
  caught: `canvas_clear` dirties the view too and runs every frame, so the app
  still spent the run loop in CA commit.

  Nothing is lost by skipping the display. Pixel assertions never went through
  the layer: `canvas_read_pixel` and `canvas_write_png` replay the command
  buffer into their own bitmap, which is why the Catalyst render probe works
  with no window at all.

### Changed

- **Sorting a table no longer reorders the app's own list.** Clicking a column
  heading is a display decision, and the built-in sorter rewrote the model list
  in place: an app holding indices into its own list, or reading it back
  expecting the order it put things in, silently got a different one because
  someone clicked a heading, with nothing to warn it. The sorter now orders the
  VIEW, the list of borrowed item pointers the table already built for
  filtering, so filter and sort compose (filter first, then order what
  survived) and the model is exactly what the app handed over. `table_item_at`
  still bridges a visible row back to its model item, and the view holds
  pointers rather than copies, so there is still no second copy of the data to
  drift. `SWING_ENVY.md` calls this the "cheap now, expensive later" item and
  asks for it before more apps bind tables directly.

### Fixed

- **Undo leaked two closures per edit, for as long as the app ran.** An
  undoable edit owns a `do` and an `undo` closure, and dropping an edit freed
  only its label. Pushing a new edit after an undo truncates the redo tail,
  which is simply how people work, so every undo-then-edit cycle abandoned
  both boxes. The overflow path at 128 edits dropped the oldest the same way.
  Both now reclaim the edit through the env's own destructor, so the
  references its captures own are released too, not just the struct. Measured
  with `leaks` on 2000 push/undo cycles: 4000 leaks / 128 KB before, zero
  after.

### Added

- `tests/undo_stack` pins the stack's rules alongside the reclaim: an edit
  runs its action on being recorded, undo and redo step and report whether
  they moved, stepping past either end is a no-op rather than a wrap, and
  pushing after an undo truncates the redo tail.

### Fixed

- **Reading a string out of the toolkit leaked it, every time.** Every
  string-returning backend entry point allocates, and none was marked `@heap`,
  the annotation that tells the compiler the caller owns the buffer. So nothing
  ever freed them: reading one text field in a poll loop leaked on every read,
  on every backend, and so did every `ui_get_s`, clipboard read and file-dialog
  result. Now annotated, and measured on 2000 reads: 2285 leaks / 83 KB before,
  277 after, which is the fixed Foundation baseline.

- **`textfield_get_text` meant two different things depending on the
  platform.** Three backends returned a BORROWED pointer while win32 returned
  an allocation, so the same ABI call leaked on Windows and, on macOS, handed
  back an autoreleased buffer valid only until the pool drained: a read whose
  result could change under the caller. All four now return an allocation, like
  the `textarea` sibling always did.

  The externs that must NOT be annotated are named in `ui/module.ae` with the
  reason, since `@heap` on a function returning a literal or a pointer into
  backend state would free memory the caller never owned.

### Fixed

- **A menu item driven from a spec ran its closure on the HTTP thread**
  (#116). Every `/widget/...` route goes through the backend's
  `dispatch_action` hook, which hops to the UI thread and blocks;
  `POST /menu/{handle}/activate` and `POST /tray/{id}/menu/activate` did not,
  and called the item's closure where the request landed. So a menu handler
  that touched a widget ran off the main thread, which the macOS main thread
  checker flags, and one that touched a GL context, whose context belongs to
  the main thread, segfaulted. A menu bar could not be driven from a spec if
  any of its items did the thing the menu is for, and the crash looked like a
  bug in the application rather than in the route. Both now dispatch as
  `AETHER_DRV_MENU_ACTIVATE` / `AETHER_DRV_TRAY_ACTIVATE`, keeping each
  route's existing reply shape. GTK4 was never affected: it services whole
  requests on the UI thread already.

### Fixed

- **Four comments told readers the toolkit was less capable than it is**, and
  three of them were long out of date. `tabs` said AppKit and win32 "render
  stacked (no strip)" and that `tab_selected` "answers -1 there": both carry a
  real strip (an `NSTabView`, and a button strip over a zstack of pages) and a
  real index. `toggle_group` said the two were "stubbed, plain checkboxes, no
  exclusivity yet": both enforce it, AppKit behind a leader handle and win32
  behind a radio-group id. `styles_for_mode` said "there is no
  appearance-change event yet, poll", when `use_styles_pair` has been
  re-theming on the OS event all along. `splitview` claimed both backends were
  plain stacks; macOS uses a real `NSSplitView`, win32 is the one that is not.
  A comment that understates the toolkit costs more than a missing feature,
  because the reader designs around it and never finds out.

### Added

- `tests/platform_claims` pins what those comments now say, so a backend
  regressing to the stub they described turns CI red instead of quietly making
  the old text true again.

- `tests/list_invariants` covers the list widgets headlessly for the first
  time: the sorter's numeric ordering (95 before 100, not after), sort
  direction toggling, a filter surviving a sort, multi-select semantics
  including its survival across a refresh, and `listbox_move`'s clamping. All
  of it was reachable only through a window before, so a regression in any of
  it would have shipped.

### Added

- **A tree can say which node was picked** (`tree_on_select`, `tree_selected`,
  `tree_select`, `tree_select_row`). The tree rendered a hierarchy and wired
  only its disclosure triangles: there was no selection, no callback and no
  reader, so an app could draw a file browser or a scene tree and had no way
  to learn what the user clicked, which is the one thing those are for.

  The selection is a NODE, not a row index. A flatten re-mints every row
  object, so a row index means nothing after an expand or collapse, and even
  the item-identity carrying that `listbox_update` now does cannot reach it.
  Expanding an unrelated branch moves the selected row and keeps it selected;
  collapsing its parent hides it while the tree goes on remembering the node,
  so re-expanding brings the highlight back. `tree_select` writes the state
  without firing `on_select`, so an app syncing its own model does not re-enter
  its own handler; `tree_select_row` is the click-shaped sibling, matching
  `table_select`.

### Fixed

- **A refresh threw away the row you had selected.** `listbox_update` rebuilds
  every row, and it cleared the selection outright: a table refreshing on a
  timer could never hold a selection at all, typing one more character into a
  search box dropped the row you were reading, and expanding a tree node
  deselected whatever was selected. The selection is now carried by ITEM
  rather than by row index, so it follows its row when an update filters or
  reorders the list, and is dropped only when the item itself is gone. The
  shift-extend anchor moves with it, instead of being left pointing into the
  previous order.

- **Sorting a table moved the selection to a different row's item.** The
  sorter rewrites the model list in place, which destroys the index-to-item
  mapping before `listbox_update` can read it, so this one cannot be carried
  from the outside: the sorter now captures the selected item before it
  reorders and re-places it afterwards. Selecting a row and sorting by any
  column leaves the same item selected, wherever it lands.

- `listbox_items`' documentation still said the app's own list handle goes
  stale after a reorder. It does not, since `listbox_move` rotates in place.

- **Every widget that shows a derived view of your data leaked it on each
  rebuild.** A tree flattening its rows, a table applying its filter, a
  listbox reordering: each built a fresh list, pointed the widget at it, and
  abandoned the previous one. The tree was the worst, its flatten mints a row
  object per visible node, so every click on a disclosure triangle leaked a
  list plus one object per row, for as long as the window stayed open. Each
  rebuild now reclaims its predecessor, after the listbox has switched to the
  new one, and never the app's own list. Measured with `leaks` on the new
  headless test: 12,286 leaks / 854 KB before, 288 / 18 KB after, and the 288
  is a fixed Foundation/NSXPC baseline that does not move when the workload
  grows 40x.

- **A search box leaked one string per keystroke.** `table_filter_text` lowers
  the needle into a fresh heap string and stores it on the table, where nothing
  reclaims it automatically. It now releases the previous one. The release
  targets the struct field directly: codegen lowers `string.release(<local>)`
  into a free guarded by that local's heap-tracking flag, and a local read out
  of a struct field is not tracked, so releasing through a local silently did
  nothing.

- **Reordering a listbox left the app's own list holding the pre-drag order.**
  `listbox_move` rebuilt the list and pointed the widget at the copy, so after
  the first drag the widget and the data the app reads back disagreed, and the
  old list leaked. A move is a rotation of the span between the two indices,
  which `set` alone expresses, so it is now done in place: no allocation, no
  leak, and the app's list is the one that moved.

### Added

- **Headless UI-logic tests** (`tests/<name>/`, run by CI phase 1c3): an `.ae`
  program that asserts against `ui/module.ae` and exits non-zero, with no
  window and no driver. Every other runtime phase needs a real window, which
  means none of them can run on a display-less box, and none can run on a
  developer machine without opening one. `tests/derived_views` is the first,
  pinning the rebuild and reorder behaviour above. `.all.ae` now scans
  `tests/**/.build.ae` so these build with everything else.

- **`styled_bg(h)` and `styled_fg(h)` are callable from Aether** (#109). Both
  are implemented on all four backends and neither had a binding, so a program
  could set a background and had no way to ask whether it was on screen. That
  is what a colour chip beside a set of sliders needs to know: a chip that
  never painted looks exactly like a chip showing a very dark colour. The `fg`
  twin is bound at the same time rather than waiting for someone to report the
  same gap again.

### Fixed

- **`styled_bg` answers from the layer for any widget that asked for a
  background** (#111). It already did that for an `NSScrollView` drawing over
  the layer and for a widget with hover or active styling, because those are
  cases where what paints and what was requested can differ. Everything else
  fell back to the stashed request, which cannot notice anything applied
  afterwards clearing the layer: the readback keeps reporting a colour while
  nothing on screen agrees.

  The old restriction existed so this would not report a colour for views that
  never asked for one. A view carrying a stash has asked by definition, so the
  rule now covers exactly those and no more.


### Added

- **`gpuview`, a widget that owns a real GL context** (#92). An app can now put
  a hardware-rendered viewport inside ordinary native chrome, instead of
  choosing between running the renderer in its own GLFW window with no panels,
  menus or dialogs, and falling back to the CPU painter in `vg/render3d.ae`.
  `on_realize` fires with the context current, `on_render` draws and the
  backend presents, `on_resize` reports the framebuffer size in PIXELS so a
  HiDPI viewport does not render into a quarter of itself.

  `gpuview_available()` answers for the backend AND the display before any view
  exists: AppKit and GTK4 host a context, win32 and UIKit report 0 today, and a
  machine with no GL device reports 0 anywhere. An app asks first and takes its
  software path, which is a defined answer rather than a widget that never
  draws.

  `gpuview_read_pixel` returns one rendered pixel as `0xRRGGBBAA`, and the
  driver exposes it at `GET /gpuview/{id}/pixel`. It renders a frame into an
  offscreen target rather than sampling the window, for two reasons that both
  read as "the renderer did not run": a double-buffered context has already
  swapped by the time you could read it, and a view with no window has no
  drawable at all, so the default framebuffer goes nowhere. Rendering offscreen
  is also what lets `spec_gpuview_demo` assert on real GPU output headlessly.


### Fixed

- **The iOS backend had fallen seven entry points behind the other three.**
  `app_quit`, `set_width` / `set_height`, `get_width` / `get_height`, the two
  borrowed-pixel blit variants and `modifiers` were implemented on AppKit,
  GTK4 and Win32 but not on UIKit, so an iOS app calling any of them would
  have failed at link. Nothing caught it: the iOS CI phase compiles the
  backend and links it against a stub, which proves what it REFERENCES
  resolves and says nothing about what it omits, and the Win32 lane only
  cross-compiles.

  All seven are implemented. Two are documented no-ops with a stated reason
  rather than a gap: iOS has no programmatic quit, because terminating your
  own app is grounds for App Store rejection, and `modifiers` is always 0
  because a touch carries none and UIKit has no pollable global modifier
  state (a hardware keyboard's modifiers arrive attached to the key event,
  which is a different question). `get_width` / `get_height` round the
  frame's edges rather than its size, so they carry the same tiling
  guarantee the other backends got in #101.

### Added

- **CI checks backend ABI parity** (`tests/scripts/check_backend_parity.py`,
  phase 1c2). Every function declared in `aether_ui_backend.h` must be defined
  in the shared sources or on all four backends. A missing entry point was
  invisible to every other phase, because nothing in CI calls it. The checker
  distinguishes a definition from a declaration by scanning from the name to
  whichever of `;` or `{` comes first, rather than by one regex, since a
  single pattern lets one match swallow a later one and silently under-report.


### Added

- **A multi-select listbox can be driven to a known state.** `listbox_select`
  on a multi listbox toggles, which can only ever say "flip this row": calling
  it twice silently undoes itself, so an app that selects a row after every add
  ends up with the wrong row selected and there was no way to keep an
  application's own selection model and the widget's in agreement.
  `listbox_set_selected(lb, i, on)` writes one row's state and
  `listbox_clear_selection(lb)` clears them all, neither firing `on_select`,
  because a state write is not a user action and an app syncing its model would
  otherwise re-enter its own click handler on every sync.
  `listbox_selected_count(lb)` saves every caller writing the same loop.

- **`listbox_selection_mode(lb, 1)` gives a multi listbox the selection
  behaviour every editor, file manager and mail client has**: a plain click
  replaces the selection, cmd/ctrl-click toggles one row, shift-click extends
  from the anchor. This could not be built on top of `on_select`, which reports
  a row index and no modifier state, so the widget does it: it already owns
  `sel_flags` and the hit testing. Mode 0, today's toggle-every-click, stays
  the default, because that is what a checklist wants and what `listbox_multi`
  has always done.

- **`modifiers()`** reports the modifier keys held right now as the same
  bitmask `window_on_key` uses (1 shift, 2 ctrl, 4 alt, 8 super/command). Real
  on all three backends. Reading the live state inside a click callback is what
  lets a widget tell a plain click from a cmd-click without every click
  callback growing an argument, which would break every existing caller.

- **`canvas_size(id, w, h)`** gives a canvas an explicit size, taking the
  CANVAS ID that `canvas_create` hands back rather than the widget handle
  underneath it. `canvas_create`'s width and height are only a natural size,
  held at low priority so a canvas can absorb a stack's slack, and a colour
  chip or a sparkline in a panel row wants an actual size instead.

### Fixed

- **A small canvas in a side panel no longer collapses that panel** (#98).
  Canvas ids and widget handles are separate counters that both start at 1, so
  the same small integer means different things to `canvas_*` and to the
  widget functions, and passing one where the other belongs was silent.
  `width(canvas_create(...), 46)` therefore pinned WIDGET number `<canvas id>`
  to 46px, which in a three-pane editor was the inspector panel: it collapsed
  to roughly the chip's own width, every child reflowed into it, and in a
  reproduction here the other two panes measured 0 as well. Nothing about it
  pointed at the real mistake, which is why it read as the canvas acting as a
  strut on its parent. `canvas_size` takes the id you are holding, and both
  `canvas_create` and `canvas_widget` now say in the API docs that the two
  numbering spaces overlap and that `canvas_widget` is the whole of the
  boundary between them.

### Added

- A `table` announces itself as a table, and its headers as column headers.
  Before this it announced nothing structural: assistive tech saw an unlabelled
  stack of buttons above a list. The ROWS were already right, because `table`
  composes a `listbox` and those rows carry the `listitem` role — which AppKit
  already maps to `NSAccessibilityRowRole` — so the structure was described
  from the row down but never from the table in.
  `table`, `columnheader` and `row` join the role vocabulary on all three
  backends: `GTK_ACCESSIBLE_ROLE_TABLE` / `_COLUMN_HEADER` / `_ROW`,
  `NSAccessibilityTableRole` / `ColumnRole` / `RowRole`, and
  `ROLE_SYSTEM_TABLE` / `_COLUMNHEADER` / `_ROW`. macOS also reads the two new
  ones back, so the driver reports the effective role rather than only the
  requested one.
  `spec_table_demo` gains a case; three of its assertions fail without the
  change.

### Added

- CI fails if any spec drops its `run_summary` verdict. Since aether v0.613.0
  `run_summary` returns the verdict rather than `exit()`-ing, and
  `run_server_test` judges a spec purely by process exit status, so a bare
  `spec.run_summary(fw)` as the last statement makes a failing suite report
  green — silence that looks like success, which is the worst failure mode a
  harness has.
  This was already documented in `ci.yml`, in capitals, directly above the
  pin. The comment did not prevent 83 specs being converted to the bare form
  in a single commit, and nothing in the pipeline could have said so. Hence a
  check rather than a note. Verified by reintroducing the bare form in one
  spec and confirming the guard names that file and line.

### Fixed

- `ui.timer` keeps firing while a slider or a scrollbar is being dragged, a
  menu is open, or a window is being resized live. `scheduledTimer` registers
  in the default run-loop mode alone, and AppKit runs all of that tracking in
  `NSEventTrackingRunLoopMode`, where a default-mode timer does not fire: an
  animation or a clock stopped dead for as long as the mouse was held down and
  jumped on release. The timer now goes into the common modes.

- The geometry a caller reads back keeps flexible children inside their parent.
  A stack divides its width exactly (96.5 + 6 + 97 + 6 + 96.5 fills a 302px
  row), but the readback rounded each child's SIZE on its own, reporting
  97/97/97 for a total of 303, so the last child looked like it hung a pixel
  past the row and "every widget fits inside its parent" was false by one
  pixel, compounding with nesting. Sizes are now the distance between two
  ROUNDED EDGES, so adjacent children tile: one child's trailing edge is the
  next one's leading edge, and three children of a 302px row report 97/97/96.
  This covers `get_width` and `get_height` and the `/widgets` and `/widget/N`
  geometry the driver reports, on AppKit and on GTK4, where the same
  independent rounding truncated instead and under-reported. Win32 already
  derived its sizes from integer edges.

- `weight()` on buttons is no longer overridden by the equal-width chain that
  a row of buttons gets by default. The chain is a required constraint and the
  proportional shares are not, so weights of 16 / 62 / 22 came out 500/500/500
  in a 1500px row with no diagnostic. A weight is an explicit instruction to
  divide space unevenly, so it now retracts the chain for that child, exactly
  as an explicit `width()` already did.

- Every spec returns its `run_summary` verdict again. A previous change in this
  series stripped the `return` from 83 of them on the strength of a local
  `~/.aether` stdlib where `run_summary` was void and called `exit(1)` — a
  stale install, not what CI resolves. The repo had already moved to aether
  v0.613.0, where `run_summary` RETURNS its verdict so that cleanup after a run
  is not skipped on exactly the failing runs that need it, and `ci.sh` judges a
  spec purely by the process exit status (`local rc=$?` / `return $rc`). A bare
  call therefore discards the verdict, and the workflow comment says plainly
  what that costs: a failing suite reports green. All 83 now return it,
  including four that were bare before and would have had the same problem.

### Added

- `table` and `tree` assert that their rows are keyboard-navigable. Both
  compose a `listbox` for their body, so both inherited the focusable rows and
  arrow-key navigation listbox gained — a wider effect than that change
  claimed. Nothing pinned it, though: a future refactor moving either off
  listbox would have taken arrow-key navigation with it, and with that the only
  way to reach those rows without a mouse, while every other assertion in both
  suites kept passing. `spec_table_demo` goes 13 to 14 cases and
  `spec_tree_demo` 3 to 4.

### Fixed

- `window_on_key` supports more than one handler. It kept a single closure, so
  every registration replaced the last and a second `window_on_key` silently
  disabled the first. `on_key` is built on it, which means two `on_key` calls
  on different widgets left only the later one working, with no error anywhere
  and nothing in the driver to show it.
  Measured on a demo holding two independent counters, each with its own
  handler: after three keys the previous code reads `a: 0  b: 3` — the first
  handler never ran at all. It now reads `a: 3  b: 3`.
  Handlers fire in registration order, and "handled" still means "at least one
  ran", so the return value means exactly what it did before.
  Found while giving the listbox keyboard navigation: a handler registered per
  row left only the final row's arrows alive, which is why that feature has to
  register once for the whole list.

### Notes

- `examples/multikey_demo` and `tests/multikey_demo/` (3 assertions, CI Phase
  5e18, spec-matrix suite `multikey`). Verified against every key-driven suite
  — listbox, keyhandler, shortcut, wshortcut, canvasscroll, navstack, overlay,
  40 assertions — since this changes the dispatch path all of them share.
- Three more stale platform claims, found by re-running the sweep from the
  earlier round with looser phrasing — the first regex missed all three because
  none of them says "only" or "no-op" in the shape it matched.
  - `canvas_render_range_rgba` said it is unsupported on "win32/macOS today".
    macOS has had a real `CGBitmapContext` path (which un-premultiplies on the
    way out, since this contract is non-premultiplied) for some time; Win32 is
    the only backend that returns 0.
  - `tray_set_icon_template` said "No-op on Linux/Win". Every backend routes to
    the same shared tray registry, so the flag is recorded — and driver-visible
    — everywhere. What is macOS-only is applying it, since an `NSStatusItem`
    renders a template image mono and adaptive while SNI and `Shell_NotifyIcon`
    have no equivalent.
  - `notify_request_permission` was described as a "macOS-only permission
    prompt". Nothing prompts on any backend: macOS delivers through
    `NSUserNotification`, which needs no runtime grant, and all three return
    granted. The comment read as though a dialog appears on macOS, which it
    does not and never did on this path.
  - `listbox_reorderable` said "a native drag gesture (GTK4 drag source/target)
    calls the same move on drop", which reads as how the gesture is implemented
    rather than where it exists. The gesture is GTK4-only: AppKit and Win32
    record the drop closure but start no drag, and the only thing that fires it
    there is the driver's route, which supplies the source index itself. So a
    user can drag to reorder on Linux and nowhere else; `listbox_move` is the
    portable path.
### Removed

- `aether_ui_animate_opacity_impl`, a second animation API that nothing used
  and that snapped instead of animating on GTK4. It was declared in the backend
  header and as a DSL extern, implemented three times, and called from
  precisely nowhere — no DSL verb wrapped it, and no example, app or test
  referenced it. GTK4's implementation set the opacity immediately, under a
  comment saying so ("For simplicity, set immediately"), so anyone who did find
  it in the header and use it would have got an instant jump on Linux and a
  real fade on the other two.
  Animated opacity already has one working path — `transition()` plus
  `style_opacity()`, which is CSS on GTK4 and a real tween on macOS and Win32,
  and is what `transitions_demo`, `overlaytr_demo` and `states_demo` exercise.
  Keeping a second, half-implemented one alongside it is the "two of a thing"
  case, and the half that was broken was the one on the primary platform.
  Win32's `Animation` struct, its array and its `anim_tick` timer proc went
  with it: they existed solely to serve this entry point.

### Added

- Listbox rows are keyboard-navigable. Up/Down move the selection, Home/End
  jump to the ends, and all four clamp rather than wrap. Selection moves
  through the same path a click takes, so `on_select` fires and
  `.aui-row-selected` moves exactly as it would for a mouse; there is one
  selection path, not two that can disagree.
  This closes a real accessibility gap rather than adding a convenience: a
  listbox already gave its rows the `listitem` role, so assistive tech was
  told "this is a list" about something that could not be reached without a
  mouse. It is also the concrete thing native `NSTableView`/`GtkListView`
  backing would have provided for free (see #8) — the a11y roles already map
  natively on both, and `vlist` already recycles, so keyboard navigation was
  the substantive remainder.
- `set_focusable(handle, on)` on all three backends, the prerequisite. Native
  controls decide focus by their own rules, but a container accepts none by
  default anywhere: `gtk_widget_set_focusable` on GTK4, `WS_TABSTOP` on Win32,
  and on macOS an `NSStackView` subclass whose `acceptsFirstResponder` answers
  from a flag — `NSView` returns NO and offers no setter, so a plain container
  could never be focused however hard `focus()` tried. The flag defaults to
  off, so an unmarked stack behaves exactly as before.

### Notes

- The listbox registers ONE key handler for the whole list rather than one per
  row. `window_on_key` keeps a single closure and each registration replaces
  the last, so a per-row `on_key` leaves only the final row's handler alive and
  arrows do nothing anywhere else. Worth knowing more generally: two `on_key`
  calls on different widgets silently disable the first.

### Fixed

- CI builds again. `9c84d786` converted all 109 build nodes to aeb Shape A
  (`bldr.build() {}`, b-free), but the pipeline pins `AEB_REF` to v0.282, which
  has no `bldr` module at all: every node failed type-checking with
  `Undefined function 'bldr.build'`, the fan-out scheduled nothing, and main
  went red for four consecutive commits. The pin moves to v0.283, the first
  release carrying `bldr`.
  It is a strict move forward: v0.282 was pinned for b1bfa5e (encode_name
  ae-escapes a dot-prefixed fan-out root, so `.all.ae` links), which v0.283
  also carries. The `AETHER_REF` pin is untouched, because `bldr` is aeb's
  module and the ae compiler needed no change to type-check against it -
  verified rather than assumed: with this repo's existing v0.553.0 and aeb
  v0.283 the whole fan-out builds, exit 0 with 0 failed nodes, while the same
  ae against v0.282 fails every node.
- The macOS leg makes Homebrew's libraries linkable. Getting past the type
  error above exposed the next one: `ld: library 'ssl' not found`. macOS
  searches `/usr/lib` and not `/opt/homebrew/lib`, and `openssl@3` is keg-only
  besides, while Linux finds these in system paths. It became load-bearing with
  the same conversion, because `ae cflags --libs` emits
  `-lssl -lcrypto -lz -lnghttp2 -lpcre2-8` for libaether.a's transitive deps
  and the `bldr` module links the runtime into the fan-out ORCHESTRATOR, where
  the old `build` module did not.
- A `textarea`'s placeholder is honoured on macOS and GTK4, not Win32 alone.
  macOS discarded the argument with a bare `(void)placeholder` and GTK4 never
  referenced it, so hint text in a multi-line box worked only on the one
  platform with no CI. Neither toolkit offers the property the field versions
  use -- `placeholderString` belongs to `NSTextField` and `placeholder-text` to
  `GtkEntry`, while a textarea is a text VIEW -- so macOS draws the hint from a
  `NSTextView` subclass when the buffer is empty, and GTK4 overlays a dimmed
  label on the view, kept in sync from the buffer's own `changed` signal so it
  is right however the text arrives.

### Added

- `/widgets` reports a `placeholder` field. Nothing exposed one before, which
  is why the gap above could not be caught: the argument was accepted by every
  backend and honoured by one, and no test could tell. It covers `textfield`
  and `securefield` too, which already worked and were equally unobserved.

### Notes

- `examples/placeholder_demo` and `tests/placeholder_demo/` (3 assertions, CI
  Phase 5e17, spec-matrix suite `placeholder`). The textarea case is the
  regression test: on the previous macOS code it reports absent while the other
  two still report their text, which isolates the gap to the textarea rather
  than to the new readback.

### Fixed

- Win32 stroked canvas text honours its font family. The `CV_STROKE_TEXT` draw
  already called `gdip_resolve_family(cmd->font_family)`; it was the command
  builder that never filled the field in, discarding the argument with a bare
  `(void)font_family`. Filled text, whose builder sits ten lines above and does
  store it, honoured the requested face, so the same string rendered in two
  different typefaces depending on whether it was filled or stroked. The
  existing cleanup already frees the field for both command kinds, so nothing
  else changes.

### Fixed

- macOS honours SVG `spreadMethod` on gradients. `extend` (0=pad, 1=reflect,
  2=repeat) was dropped with a "not yet honored" note, so every gradient
  rendered as pad while GTK4 (`CAIRO_EXTEND_*`) and Win32 both honoured it.
  Measured through the driver on a red-to-blue band spanning x=0..50 of a
  200-wide canvas with repeat: x=55, 75, 105 and 150 all read `0x0000FF`, flat
  blue to the edge. They now cycle back through red every 50px.
  CoreGraphics genuinely has no reflect or repeat -- `CGGradient` offers pad
  and nothing else -- so rather than ask the gradient to tile, the stops are
  pre-tiled: a stop list covering `reps` copies either side is built in
  gradient-parameter space and the axis (or radius) is stretched by the same
  factor, so tile k lands where the k-th repeat belongs. Reflect mirrors odd
  tiles. `reps` comes from the clip bounding box projected onto the gradient
  axis, so it covers exactly what is visible, and is clamped because a
  degenerate axis would otherwise ask for an enormous stop array.
  Offsets are clamped and kept non-decreasing: `CGGradient` requires a
  monotonic location array and misdraws silently otherwise.

### Notes

- `examples/gradspread_demo` and `tests/gradspread_demo/` (5 assertions, CI
  Phase 5e16, spec-matrix suite `gradspread`) cover it. Asserted by channel
  comparison rather than exact colours, because the value at a sample depends
  on antialiasing and per-backend rounding and pinning one would test the
  rasteriser instead of the spread. Two of the three cases fail on the previous
  code.

### Fixed

- macOS paints `style_hover` and `style_active` instead of only recording them.
  The colour went into an associated object that nothing but the driver's own
  readback ever consulted; no draw path used it, so a control styled with
  `style_hover` still "read as dead" on this backend, which is the exact thing
  that verb's own comment says it exists to prevent. GTK4 does it with a
  `:hover` CSS rule and Win32 in its owner-draw path; macOS now applies the
  colour to the view's layer, with active beating hover and the base
  `style_bg_color` restored when neither applies.
  Both routes go through one helper so they cannot drift: the driver's
  simulated hover/press, and a real `NSTrackingArea` armed the first time a
  state style is set. The clear paths repaint too, which the first cut missed,
  leaving the last hovered widget wearing its hover colour permanently.
- The driver's `bg` readback answers for the state the widget is actually in,
  on both backends. macOS reads the layer that paints (extending the rule the
  scroll-view arm already followed); GTK4 reconstructs it from the widget's
  real state flags, because the `:hover` / `:active` CSS genuinely paints there
  but GTK exposes no getter for the background a widget currently renders. The
  colours are recorded from the same values the CSS is generated from, so the
  two agree by construction. Without this the readback reported the resting
  colour for a widget that was visibly in another state. Deliberately narrow: reading the layer for every view
  changes what the field MEANS, from "the background that was set" to "whatever
  the layer happens to paint", and made the injected banner start reporting a
  colour it never asked for.

### Notes

- `examples/hoverpaint_demo` and `tests/hoverpaint_demo/` (5 assertions, CI
  Phase 5e15, spec-matrix suite `hoverpaint`) cover it, with three distinct
  colours so each state is identified by WHICH colour rather than by "it
  changed". The round trip is asserted, not just the states: releasing must
  fall back to hover rather than base while the pointer is still over the
  widget, and leaving must restore the base. Both were wrong in the first cut
  and only the round trip caught them.

### Fixed

- macOS honours group opacity. `canvas_group_begin` / `canvas_group_end` were
  two empty stubs there, so an SVG `<g opacity="0.5">` painted **fully opaque**:
  measured through the driver, a 0.5 group over white read `0xFFFF0000` instead
  of `0xFFFF7F7F`. This is the same defect the Win32 backend's own comment
  records for `mememe.svg`, fixed there and left standing here. macOS now
  composites the group into one `CGContextBeginTransparencyLayer` and paints it
  once at the group alpha, matching GTK4's `cairo_push_group` +
  `cairo_paint_with_alpha`.
  CoreGraphics takes a transparency layer's alpha from the gstate **at begin**,
  while the alpha arrives with the end command, so the replay looks ahead for
  the matching end and sets it first. The look-ahead is depth-counted: a nested
  group's end must not be mistaken for the outer one's.

### Notes

- `examples/groupalpha_demo` and `tests/groupalpha_demo/` (4 assertions, CI
  Phase 5e14, spec-matrix suite `groupalpha`) cover it, with two squares
  overlapping by half inside a 0.5 group. Two assertions because there are two
  distinct wrong answers: dropping the alpha (the stub, which fails the first)
  and applying it per child, which leaves the overlap darker than either square
  and fails the second. The second passes trivially on the old code, which is
  exactly why both are there.

### Fixed

- `canvas_clip_rect` clips on Win32. It was a silent no-op there: the impl
  discarded all five arguments and the paint replay had no case for the
  command at all, while macOS and GTK4 both push it and honour it. Since
  `vg/live.ae` emits one at scene-flush start to enforce the SVG viewport's
  `overflow:hidden`, **every AeVG live scene drew past its viewport on Windows
  and nowhere else**. Both Win32 replay paths now honour it: `IntersectClipRect`
  on the GDI path, `GdipSetClipRectI` with CombineMode Intersect on the GDI+
  one, each matching the documented semantic of narrowing the current clip for
  the rest of the frame. Both also reset the clip when a replay starts, because
  the `read_pixel` path reuses one cached DC across calls and a clip left by
  the previous replay would shrink the visible area a little more every frame.

### Notes

- The clip primitive now has a test that asserts clipping. It had none:
  `vg/test/test_canvas_clip.ae` wrote a PNG, checked the write returned 1 and
  told a human to "inspect" it, despite a header comment claiming it asserted a
  pixel inside the clip and one outside; and it was in no CI run list, so it
  never ran. It is replaced by `examples/canvasclip_demo` plus
  `tests/canvasclip_demo/` (5 assertions, CI Phase 5e13, spec-matrix suite
  `canvasclip`), which reads real pixels through `GET /canvas/{id}/pixel` and
  runs on both backends CI has.
  Scope stated plainly: there is no Windows CI, so that spec does not prove the
  Win32 fix. It pins the contract the fix implements and stops macOS and GTK4
  regressing. It asserts "inside is red, outside is NOT red" rather than an
  exact background value, because the offscreen replay's background differs per
  backend and pinning one would test the wash instead of the clip.

### Fixed

- Six stale platform-support claims corrected. Each said a verb was GTK4-only
  or a no-op on macOS/Win32 when all three backends had implemented it, in
  some cases years of commits ago. These are not cosmetic: a comment saying
  `weight()` does nothing off GTK4 sends an app to build a workaround for a
  feature CI already proves works.
  - `weight()` said "GTK4 only; no-op on win32/macOS". Real on all three, and
    `spec_weightclamp_demo` asserts the min-clamp on macOS and Linux in CI.
  - `canvas_on_key` said "macos/win32 stubs". Real via `-keyDown:` and
    `WM_KEYDOWN`.
  - `canvas_on_release` said "no-op on backends without a release bridge yet".
    Real via `-mouseUp:` and `WM_LBUTTONUP`. `spec_rubiks_cube` and
    `spec_frames_demo` drive both paths in CI.
  - `context_menu_item` said "AppKit/Win32 are no-op stubs". macOS hands the
    items to `-[NSView setMenu:]`, Win32 pops a `TrackPopupMenu` from
    `WM_CONTEXTMENU`; `spec_context_menu` covers it.
  - `add_css_class` said "GTK-only, no-op stubs elsewhere", which reads as
    "does nothing". The class list is tracked on all three (it is how the
    driver reports selection state and how `.aui-row-selected` works
    everywhere); what is GTK4-only is applying STYLE from it, since the other
    two have no stylesheet engine.
  - `aether_ui_win32.c` carried "not yet implemented on Win32... No-op stub"
    directly above a later note saying the opposite. The stale sentence had
    been left in place rather than replaced.
  `on_layout`'s comment already records this exact rot happening once before,
  which is why it now states which backend does what rather than naming one.

### Added

- `canvas_on_scroll` is wired on macOS and Win32, not GTK4 only. It was an
  honest no-op elsewhere, documented as such at the DSL, but the consequence
  was that a shipped app's scroll-to-zoom (`apps/turtle`) did nothing on two of
  the three platforms, and the boxed closure handed in was discarded and
  leaked. AppKit gets a real `-scrollWheel:` (precise deltas when the device
  reports them, coarse `deltaY` otherwise), Win32 a `WM_MOUSEWHEEL` in the
  canvas proc.
  **Each backend converts to the DSL's convention rather than passing its
  platform's own sign through**: `dy < 0` is "away from the user", the
  conventional zoom-IN direction. AppKit's `scrollingDeltaY` is the opposite
  sign and flips again under natural scrolling, which
  `-isDirectionInvertedFromDevice` reports; Win32's wheel delta is the opposite
  sign and arrives in multiples of `WHEEL_DELTA`, so it is divided into notches
  rather than handing an app a number 120x larger on Windows alone. Getting
  either wrong never fails loudly, it silently inverts or over-scales zoom, so
  both are written out longhand.
- Driver route `POST /canvas/{id}/scroll?dx=&dy=`, on all three backends, so
  the above is testable at all. A canvas with no handler answers 404
  ("unwired") rather than 200, matching the other canvas verbs.

### Notes

- `examples/canvasscroll_demo` and `tests/canvasscroll_demo/` (5 cases, CI
  Phase 5e12, spec-matrix suite `canvasscroll`) cover it. The spec asserts the
  SIGN, not merely that something fired. It states plainly what it cannot
  prove: the route fires the closure the backend stored, so it shows the
  closure is kept and the app sees the documented convention, but nothing
  generates a real `-scrollWheel:` or `WM_MOUSEWHEEL`. That is the driver's
  standing blindness for input paths, which is why the conversion arithmetic
  is spelled out in each backend instead of folded into the call.

### Fixed

- GTK4's `timer_cancel` is idempotent, like the other two backends. It handed
  the raw `GSource` id back as the timer handle and passed it straight to
  `g_source_remove`, so cancelling twice, or cancelling a handle whose timer is
  already gone, raised `GLib-CRITICAL: Source ID N was not found when
  attempting to remove it`, which is fatal under `G_DEBUG=fatal-criticals`. The
  same call is a harmless no-op on macOS, which invalidates an already-nil
  `NSTimer`, and on Win32, which finds no live entry in the table it keeps.
  GTK4 now keeps that table too, so a handle names an entry of ours rather than
  a GLib source directly.
  Two things this is NOT, both measured rather than assumed, so the next reader
  need not re-derive them: GLib does not recycle source ids, so a stale handle
  could not have named someone else's source; and removing a source from inside
  its own dispatch, which `canvas_on_hover`'s watchdog does, raises nothing.

### Notes

- The timer verbs had no spec coverage. `examples/timer_demo` and
  `tests/timer_demo/spec_timer_demo.ae` (4 cases, CI Phase 5e10, spec-matrix
  suite `timer`) now cover them, and that phase runs with
  `G_DEBUG=fatal-criticals` so GLib misuse is a failure a spec can see rather
  than a line in a log: nothing the driver reports changes when a CRITICAL is
  raised, so without it the bug above is invisible from out here.
- A survey of the DSL surface found 96 of 382 public verbs are never called
  from any example, app or spec. Some are thin wrappers over ABI the C suite
  does cover, so it is an upper bound, but it is the same gap the sheet and
  timer defects were sitting in.

### Fixed

- Win32 gradient stops clamp all four colour components, not just alpha. Red,
  green and blue were built from the same float input and shifted into their
  own bytes unclamped, so a stop component outside `[0,1]` spilled into the
  neighbouring channel instead of saturating. The sibling helper that packs a
  solid colour had always clamped all four.

### Notes

- The Win32 cross-compile gate now runs at `-Wall -Werror`. It deliberately ran
  at the default level while there was a backlog of pre-existing warnings,
  because failing someone's change for six warnings it did not introduce
  teaches people to ignore the gate. The backlog is zero, so the ratchet
  closes: this is the one backend nobody here can run, and the compiler is the
  only reader it gets. It paid for itself immediately, since
  `-Wmisleading-indentation` is what surfaced the unclamped gradient stops
  above.
- GTK4 honours `AETHER_UI_HEADLESS` when presenting a sheet. It called
  `gtk_window_present` unconditionally, so a headless run put a real sheet on
  the desktop, on the backend CI uses for Linux, against a contract
  `tests/test_widgets.c` states in its own header and names `sheet_present` in.
  It now realizes without mapping, exactly as `window_show_impl` forty lines up
  already did. macOS already guarded it and Win32 got it for free by
  delegating to `window_show_impl`.
- Dismissing a sheet unregisters the widgets inside it. No backend did, so a
  dismissed body stayed listed in `/widgets` forever; on GTK4 the registry
  holds raw, unreffed pointers and destroying the window finalizes its
  children, so those entries dangled rather than merely leaked. On macOS the
  unregister happens in `sheet_dismiss` itself rather than only from
  `windowWillClose:`, because `-endSheet:` ends the modal session without
  closing the window and sends no willClose. That is the path taken whenever
  the app is not headless, so a headless-only test never reaches it.
- macOS stops registering a dead widget for every sheet created. The sheet's
  own `contentView` was registered and the handle thrown away
  (`register_widget_typed(...) * 0 + idx`) under a comment saying callers could
  reference it by handle. They never could: the caller gets the sheet index,
  `sheet_set_body` replaces that `contentView` moments later, and the type it
  was tagged with has no entry in the name table, so the orphan reported as a
  plain `"widget"`. The two enum values left unused by its removal are gone
  with it.

### Notes

- The sheet verbs had no coverage at all, in C or over the driver. They now
  have both: `examples/sheet_demo` with `tests/sheet_demo/spec_sheet_demo.ae`
  (5 cases, CI Phase 5e10 and a `sheet` suite in the spec matrix), and a
  `sheets` case in the C suite, which takes it from 55 to 61 assertions. Four
  of the five spec assertions fail on the previous code.

### Fixed

- Widget removal now releases the per-handle state that lives outside the core
  registry arrays. On macOS a retired `draggable()` widget kept its drag payload
  string; on Windows a retired tinted `image()` or `file_icon()` kept its base
  bitmap and icon. Handles are never recycled, so nothing inherited the stale
  value, but nothing freed it either: every list rebuild (`each_update`,
  `vlist`, `listbox_update`) retires its rows, so a list that repopulates leaked
  once per row per rebuild. On Windows those were GDI objects, which a process
  has a hard quota of, so a long-lived tinted list could eventually stop drawing.
  GTK4 was already correct here, it attaches the same state with
  `g_object_set_data_full` and the widget's own finalize releases it.
- An opacity tween in flight now ends when its widget is removed. On macOS the
  tween object stayed in the handle-keyed table forever, so an animated row
  leaked one per rebuild; the weak view reference meant it stopped animating,
  but nothing dropped the entry. On Windows the tween runs on a thread timer
  rather than a window timer, so destroying the window did not stop it and it
  kept waking at 60Hz against a dead window until its duration elapsed.
- Closing an overlay now unregisters its widget subtree instead of only
  detaching it, on all three backends. Every open/close cycle previously
  stranded the whole card in the widget registry: the census grew by one entry
  per widget per cycle and never fell, and because the click table still held
  the dead card's callbacks the driver could click a button inside a dialog
  that no longer existed. Those callbacks capture the app's overlay-handle
  variable, which by then names a different, live overlay, so clicking a
  destroyed card's Dismiss dismissed the open one.
  On GTK4 this was worse than a leak. The registry holds raw, unreffed
  `GtkWidget*`, and `gtk_overlay_remove_overlay` drops the last reference, so
  the stale entries were dangling pointers rather than retained widgets.
  On Windows the scrim was destroyed without being marked dead first, the order
  the same file's other removal paths document as mandatory, and the content
  window was never destroyed at all, only hidden and reparented onto the
  holder, so every dialog ever opened stayed alive as a real window.
  `spec_overlay_demo` gained two cases covering it; they fail on the previous
  code and pass now.
- Closing a window now unregisters the widgets inside it, on all three
  backends. Each backend flipped the window's own `live` flag and stopped
  there, so every open/close cycle stranded the window's whole widget subtree:
  the census never fell, and a label inside a closed window still answered
  `/widget/{id}` with `"visible":true`. Measured on `multiwindow_demo`, the
  registry went 11, 15, 19 over three cycles and accumulated a stale label
  each time; it now returns to its baseline after every close.
  On GTK4 this was worse than a leak, for the same reason as the overlay case:
  the registry holds raw, unreffed `GtkWidget*` and destroying a window
  finalizes its children, so the stale entries were dangling pointers. The
  unregister runs from the `destroy` handler, which covers a close from the
  title bar as well as `window_close`.
- macOS reports an open secondary window as open. It had no window delegate, so
  it inferred the answer from `-isVisible`, and the headless contract is that a
  window is never ordered onto the desktop: a window `window_show` had opened
  read as closed, and `/windows` said `live:false` for it while GTK4 and Win32,
  which both keep an explicit flag, said true for the same program. The
  existing spec asserting `live:false` after a close was therefore passing on
  an answer that had been false all along. macOS now keeps the same explicit
  flag, cleared from `windowWillClose:` so a title-bar close is observed too.
  `spec_multiwindow_demo` gained two cases; both fail on the previous code.

### Added

- **macOS desktop notifications now post for real — `NSUserNotification`**
  (`aether_ui_macos.m`). The mac `notify` / `notify_full` were registry-only
  stubs; they now deliver an `NSUserNotification` via
  `NSUserNotificationCenter`, matching the gtk4/libnotify path (register
  first, then show). `NSUserNotification` is used rather than the modern
  `UNUserNotificationCenter` because the latter requires a signed `.app`
  bundle, which the aether-ui CLI apps are not; it is the peer of
  win32/toast + gtk4/libnotify. A shared `NSUserNotificationCenterDelegate`
  — held in a static strong ref because the center's `delegate` is weak —
  forces presentation while the app is frontmost and routes activation to
  `aether_ui_notif_emit_click` (resolving the registry id carried in
  `userInfo`), the same dispatch the AetherUIDriver `/notifications/{id}/click`
  route uses. `tag` maps to the notification `identifier` so a same-tag
  notification replaces the previous one; `icon_path` becomes the
  `contentImage`. Wrapped in a `-Wdeprecated-declarations` pragma so the
  `-Werror` build stays green (NSUserNotification is deprecated since 10.14
  but still functions un-bundled). Native macOS tray (`NSStatusItem`) remains
  the next TODO; verified on macOS CI (the `.m` cannot build on Linux).

- **Linux system tray now renders for real — StatusNotifierItem + DBusMenu over GDBus** (`aether_ui_sni.{h,c}` (new), `aether_ui_system_extras.{h,c}` (menu-item enumeration helpers), `aether_ui_gtk4.c` (tray impl forwards to SNI, `app_run_headless` runs `g_main_loop_run`), `aether_ui_macos.m` / `aether_ui_win32.c` (own `app_run_headless` that parks until killed; native tray remains TODO on those backends), `build.sh`, `tests/test_sni_dbus.sh` (new — 9 assertions)). The GTK4 tray is no longer "registry-only with a TODO comment" — it claims a per-process bus name `org.kde.StatusNotifierItem-<pid>-<n>`, exports the `org.kde.StatusNotifierItem` and `com.canonical.dbusmenu` interfaces on `/StatusNotifierItem` and `/MenuBar` respectively, and `RegisterStatusNotifierItem`s against `org.kde.StatusNotifierWatcher`. The icon appears in the desktop's status area (GNOME with `gnome-shell-extension-appindicator`, KDE Plasma, XFCE+`xfce4-sntray-plugin`, Cinnamon, Budgie — every modern Linux DE that speaks SNI). The path forward called out in `system-tray-status-icon-needed.md` is now the implementation; the GTK3 libayatana-appindicator dead-end is not a dependency. **Distro-agnostic**: the only library dep is GIO (part of glib2 — `libglib2.0-dev` on Debian/Ubuntu, `glib2-devel` on Fedora/RHEL, `glib2` on Arch, etc.), which is already a transitive dep of GTK4 wherever aether-ui builds. Wayland-clean (the GTK3 appindicator path has Wayland edge cases; SNI is pure D-Bus and display-server agnostic). When the StatusNotifierWatcher is absent (minimal CI images, headless server with no DE), `RegisterStatusNotifierItem` fails gracefully and the existing registry-only path keeps the AetherUIDriver routes working — `tests/test_tray_notif_driver.sh` (19 assertions, headless mode) still passes either way. Wiring: `aether_ui_tray_create_impl` calls into SNI when not headless; `tray_set_tooltip` / `_set_menu` / `_set_icon_for_state` emit `NewToolTip` / `LayoutUpdated` / `NewIcon` so the host re-reads. SNI `Activate`/`SecondaryActivate` and DBusMenu `Event/clicked` bottom out in the same `aether_ui_tray_emit_click` / `_menu_activate` dispatch helpers as the AetherUIDriver routes — single source of truth, two delivery channels.

- **System-tray surface — `tray_icon` / `tray_set_tooltip` / `tray_set_menu` / `tray_set_icon_for_state` / `tray_set_icon_template` / `tray_seal`, plus `app_run_headless`** (`aether_ui.ae`, `aether_ui_backend.h`, `aether_ui_system_extras.{h,c}`, `aether_ui_gtk4.c`, `aether_ui_macos.m`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `example_tray.ae`, `tests/test_tray_notif_driver.sh`). Phase 1 of `system-tray-status-icon-needed.md` lands the cross-backend DSL surface, a shared registry that owns each tray record (name, tooltip, menu_handle, reactive icon state, left-click closure, sealed flag), and AetherUIDriver routes `GET /tray`, `GET /tray/{id}`, `GET /tray/{id}/icon`, `POST /tray/{id}/click`, `POST /tray/{id}/menu/activate?label=…`, `POST /tray/{id}/set_tooltip?v=…`. The driver routes go through both the per-backend GTK4 server and the shared `aether_ui_test_server.c` (used by Win32) so the same HTTP surface works on Linux and Windows today. Real native tray wiring is left as a per-backend TODO with rationale: libayatana-appindicator's only available variant on Debian/Ubuntu is GTK3-linked, which conflicts with GTK4 at the `#include` level (same trap as the existing menu stubs); a StatusNotifierItem-over-GDBus implementation is the GTK4-friendly path forward. macOS and Win32 backends share the same registry-only shape; their real implementations need NSStatusItem and Shell_NotifyIcon respectively. Phase 1 unblocks AvnSync v2's DSL-side wiring + CI tests against the AetherUIDriver. `tests/test_tray_notif_driver.sh` is 19 assertions covering record introspection, click → callback → side-effect, menu-item activate → state transition → icon swap, unknown-item 404, tooltip update.

- **Desktop notifications — `notify(title, body)` and `notify_full(title, body, icon, tag) callback { … }`** (same files as the tray entry, plus `AEUI_HAVE_LIBNOTIFY` in `build.sh`). Phase 1 of `desktop-notifications-needed.md`. On Linux the GTK4 backend wires real `libnotify` (NotifyNotification with `"default"` action callback for click, `"closed"` signal for dismiss) when `pkg-config --exists libnotify`; without the lib, notifications still land in the registry so AetherUIDriver tests pass. macOS and Win32 ship registry-only stubs (TODOs reference UNUserNotificationCenter and `Windows.UI.Notifications.ToastNotificationManager`). Driver routes `GET /notifications`, `POST /notifications/{id}/click`, `POST /notifications/{id}/dismiss`. Tag-replace semantics matching libnotify `replaces_id` / UN identifier / Toast `tag+group` — passing the same `tag` to a follow-up `notify_full` reuses the slot. `notify_request_permission()` returns 1 on Linux/Win (no-op) and is wired through the same path on macOS for a future UNUserNotificationCenter implementation.

### Fixed

- **`clear_children` / `remove_child` now really remove, on every backend, and the removed widgets leave the AetherUIDriver registry** (`aether_ui_gtk4.c`, `aether_ui_win32.c`, `examples/rebuild_demo/` (new), `tests/rebuild_demo/spec_rebuild_demo.ae` (new, 4 cases), `ci.sh` Phase 5e2, `tests/spec_matrix.sh` suite `clearchildren`). Closes #1. Two separate defects, both invisible to a status-code-only test because every call answered 200. GTK4 also lost the cell entirely when `grid_place` reparented it: `gtk_widget_unparent` drops the parent's reference, which is normally the last one, so the child was finalized before `gtk_grid_attach` ran (`Gtk-CRITICAL: assertion GTK_IS_WIDGET (child) failed`, three silently missing cells). It now holds a reference across the reparent, the same idiom the menubar reparent already used. Removal on GTK4 also unregisters the widget subtree explicitly rather than waiting for the `g_object_weak_ref` planted at registration: a removed widget is not necessarily finalized (GTK can still hold a reference), and until it is, the driver kept listing it and kept firing its callback from a stale id. GTK4 handled a `GtkBox` parent and nothing else: a grid, flow box, scrolled window, overlay or paned child was never unparented, so the cell stayed on screen AND stayed in the registry (the slot is cleared by the widget's weak ref on finalize, which cannot run while the parent still holds the last reference). It now dispatches on the container type, mirroring every arm of `aether_ui_widget_add_child_ctx` plus `grid_place`, and falls back to `gtk_widget_unparent`. Win32 `remove_child` called `DestroyWindow` without `mark_subtree_dead`, the flag the driver actually reads: since the registry never shrinks and Windows recycles `HWND` values, the removed widget kept reporting a live type and `POST /widget/<id>/click` kept firing its callback. `clear_children` and `navstack_pop` had already been fixed this way; `remove_child` was the one left. macOS was already correct via `unregister_view_tree` and is now gated by the same spec. The new example rebuilds a grid (not a box) and a stack (a box) so all three backends exercise both shapes, and the spec asserts all three halves of removal: gone from `/widgets`, stale id refused with 404, and no callback fired.

- **The documented build path works again: `build.sh` links the shared driver on Linux, says which file it could not find, and builds the C suites** (`build.sh`, `README.md`, `ci.sh` Phase 1c, `tests/test_widgets.c`, `benchmarks/bench_widgets.c`, every `examples/*/*.ae` and `apps/*/*.ae` header comment). Closes #24. Four things were broken for anyone following the README. (1) `build.sh`'s Linux/FreeBSD branch never linked `backend/aether_ui_test_server.c`, which the GTK4 backend now calls into since the driver was unified; the aeb path links it, `build.sh` did not, so `./build.sh <example>` on Linux produced a `.c` and then died at link with undefined `aether_ui_test_server_*`, which is exactly the "there is a counter.c, no exe" in the report. (2) The quick start told you to build `example_counter.ae`, a flat filename that has not existed since every example moved into its own directory; a missing source now names the path it tried and, when a same-named example or app exists, prints the real command. (3) The README's first code sample called `aether_ui.` (the module is `ui`) and used `root_vstack` inside a `window` block, which the README's own Surfaces section says renders blank; the sample is now the one from `examples/counter` and compiles as written. Every `example_*.ae` path in the README, the example table, the architecture table, and each example's own header comment now points at a file that exists, and every relative link in the README resolves. (4) `tests/test_widgets.c` and `benchmarks/bench_widgets.c` had not compiled in a long time (a stale `../aether_ui_backend.h` from before the `backend/` move, plus a six-argument call to the eight-argument `canvas_stroke` ABI), because nothing in the repo built them. `build.sh` now accepts a `.c`/`.m` source and links it against the platform backend like any app, and `ci.sh` Phase 1c builds and runs the widget suite (47 assertions, headless) so it cannot rot unnoticed again. Also drops a dead `--lib aevg` case from `build.sh`, left behind when the AeVG tree became `vg/`.

- **`/overlays` reports `exit_played`, a sticky record that an exit tween ran, so the transition spec stops being a race** (`backend/aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `tests/overlaytr_demo/spec_overlaytr_demo.ae`). `exiting` is true only WHILE the tween plays, 200ms in the demo, and the spec sampled it by polling. When the first poll lands after the tween has finished the fact is gone for good, and no amount of further polling recovers it, so the phase failed on a loaded macOS runner while passing everywhere else. Measured directly: immediately after Close the entry reads `live:1, exiting:1`; 300ms later it reads `live:0, exiting:0` and there is nothing left to observe. `exit_played` is set beside `exiting = 1` and never cleared, which works because the overlay table is never compacted (closed entries stay listed with `live:0`), so the spec can now ask the question it actually means, did the exit animate before removal, at any time after the click. The animations-off contract gained an assertion rather than losing one: `exit_played` must be 0 there, since no tween ever started. GTK4 initialises the new field explicitly at entry creation, where the entry comes from `realloc` with no `memset` and every field is set by hand; macOS and win32 `memset` the entry, so they need nothing.

- **Native folder picker, and a start directory for the file chooser: `pick_folder(title, start_dir)`, `open_file(title, start_dir)`** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `ui/module.ae`, `apps/maerkdown/maerkdown.ae`, `tests/test_widgets.c`). Closes #9. Open and save were already there; the folder picker, the third verb the issue asked for, was missing entirely, which is what blocked a file manager's "New in..." flow. GTK4 gets `GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER` through the existing chooser helper (with a `_Select` accept label rather than `_Open`); macOS folds both pickers onto one `NSOpenPanel` differing only in `canChooseFiles` / `canChooseDirectories`; win32 uses `SHBrowseForFolderW` with `BIF_NEWDIALOGSTYLE`, matching the generation of API the rest of that file already speaks (`GetOpenFileNameW`), with the start folder delivered via the documented `BFFM_SETSELECTION`-on-init callback. **API change**: `open_file` now takes a second argument, the folder to open in ("" for the platform default); the one in-tree caller is updated. All three verbs keep the `AETHER_UI_HEADLESS` contract from `LLM.md`, and `tests/test_widgets.c` now asserts it: the suite calls each chooser headless and requires an empty string back. That test is deliberately shaped so a backend that forgets the guard HANGS CI rather than failing quietly, which is the loudest available signal for a modal with nobody to dismiss it. Verified 50 passing on both the AppKit and the GTK4 build of the suite.

- **`text_truncate(handle, mode)`: ellipsise a label that will not fit, "none" | "head" | "middle" | "tail"** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `ui/module.ae`, `examples/typo_demo`, `tests/typo_demo/spec_typo_demo.ae`). Closes #14. Alignment (`text_anchor`) and wrapping (`text_wrapped`) were already there on all three backends; truncation was the missing third, which is why an app had to pre-trim paths in model code to keep a label inside its box. `PangoEllipsizeMode` on GTK4, the cell's `NSLineBreakByTruncating*` on AppKit, `SS_ENDELLIPSIS` / `SS_PATHELLIPSIS` on win32. The driver reports it on every text widget as `"truncate"`, and reports the mode that was actually APPLIED rather than the one requested: a Win32 STATIC has no head ellipsis, so head degrades to tail there and the getter says tail, following the same honesty rule as `overlay_material_effective` for a blur that degraded to a tint. `typo_demo` gained the three ellipsised labels, an untouched control, and a label naming the backend, so the spec can assert the exact effective mode on the platform answering rather than settling for a weaker cross-platform claim. Verified 5 passing on AppKit and on a GTK4 build.

- **`file_icon(path)` and `set_file_icon(handle, path)`: the icon the OS uses for a KIND of file** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `ui/module.ae`, `examples/fileicon_demo/` (new), `tests/fileicon_demo/spec_fileicon_demo.ae` (new, 3 cases), `tests/test_widgets.c`, `ci.sh` Phase 5e3, `tests/spec_matrix.sh` suite `fileicon`). Closes #4. `image(path)` loads a file as a picture, which only helps when the file IS a picture; a file browser needs the other question answered, and had been falling back to emoji glyphs. `NSWorkspace iconForFile` on macOS, the `GIcon` from `g_file_query_info` (falling back to `g_content_type_guess`) on GTK4, `SHGetFileInfoW` with `SHGFI_USEFILEATTRIBUTES` on win32. **A path that does not exist still answers**: every backend falls back to the extension, which is what a listing needs to draw a row before it has stat'ed it. `set_file_icon` rebinds a live widget, the shape a recycled list row needs, and on win32 it destroys the icon it replaces so a list that re-icons on every repaint does not leak a handle a row. The driver now reports `"has_image"` on image widgets, which is what lets a spec tell a real platform icon from an empty box: the demo's last icon starts empty on purpose, so the rebind has something observable to change. Verified 3 passing on AppKit and on a GTK4 build, and the C suite (55 passing on both) covers the ABI directly, including the empty-path and missing-path cases.

- **macOS: a scroll area shows content smaller than its viewport, and can be themed** (`aether_ui_macos.m`, `aether_ui_test_server.c` readback, `examples/scrollbg_demo/` (new), `tests/scrollbg_demo/spec_scrollbg_demo.ae` (new, 3 cases), `ci.sh` Phase 5e4, `tests/spec_matrix.sh` suite `scrollbg`). Closes #6. A grid inside `scrollview() { }` rendered nothing on AppKit. Measured through the driver before the fix: the document view sat at `y=360` in a 360-tall window with `w=0,h=0`, and its four cells piled up at a single point with zero width. Two causes. `setDocumentView:` left the document view with `translatesAutoresizingMaskIntoConstraints` off and no constraints of its own, so it had no size at all, and AppKit's clip view is bottom-left origin, so content smaller than the viewport sits below the visible area rather than at its top. The scroll view now uses a flipped clip view (matching every other container in this backend) and pins the document view's leading, top and width to it, leaving height to the content, which is what makes it scroll. After the fix the same grid reads `y=24, w=414, h=54` with its cells in a real 2x2. Separately, `set_bg_color` set only the layer colour, which an `NSScrollView` paints its own background straight over, so `style_bg_color` on a scroll area did nothing visible; it now sets the scroll view's own `backgroundColor` and turns `drawsBackground` on (creation leaves it off). The driver's `bg` readback for a scroll view answers from that property rather than from the stashed request, because the old readback reported a theme that was not on screen. The demo carries an unstyled scroll area beside the styled one so the spec's colour assertion has a control.

- **`window_on_key(cb)` and `on_key(widget, cb)`: a handler for ANY key, with modifiers** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `ui/module.ae`, `examples/keyhandler_demo/` (new), `tests/keyhandler_demo/spec_keyhandler_demo.ae` (new, 4 cases), `ci.sh` Phase 5e5, `tests/spec_matrix.sh` suite `keyhandler`). Addresses the one part of #18 that was genuinely missing: every shortcut verb answers "was THIS combo pressed", while type-ahead asks "what was pressed", and that cannot be built by registering one shortcut per letter. `cb(key_name, mods)` with names matching `canvas_on_key` ("Left", "BackSpace", "a") and mods as a bitmask (1 shift, 2 ctrl, 4 alt, 8 super/command). It fires only when no shortcut consumed the key, so accelerators keep priority, and never swallows it, so the focused widget still receives what was typed: on GTK4 that is a BUBBLE-phase key controller returning FALSE, on macOS the existing local key monitor falling through after `shortcut_dispatch` declines. `on_key(widget, cb)` is built on `window_on_key` plus `focused_widget`, exactly as `widget_shortcut` is built on `shortcut_when`, so there is one key path rather than two that can disagree. **The driver path had to be made to agree with the real one**: `combo_normalize` lower-cases, so `POST /window/key?combo=BackSpace` was delivering `backspace` while an actual keypress delivered `BackSpace`, which would have had every spec asserting a string the app never receives. The canonical spellings are now mapped back on the driver path. win32 registers the handler and answers the driver route; its real `WM_KEYDOWN` translation is the same missing piece already noted for its shortcut registry. Verified 4 passing on AppKit and on a GTK4 build, including that a bound `Ctrl+R` fires its shortcut and does NOT also reach the key handler.

- **`image_fill(handle, mode)`: original / contain / cover / stretch** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `ui/module.ae`, `examples/imagefill_demo/` (new), `tests/imagefill_demo/spec_imagefill_demo.ae` (new, 3 cases), `ci.sh` Phase 5e6, `tests/spec_matrix.sh` suite `imagefill`). Addresses the fill-mode half of #16. `image_size` set a bounding box but said nothing about how the picture fills it, so a thumbnail distorted or overflowed. GTK4 moves its picture widgets from `GtkImage` to `GtkPicture`: `GtkImage` is an icon widget that always scales down keeping aspect, so cover and stretch are not expressible on it, while `GtkPicture` has exactly these four as `content-fit` (`file_icon` stays on `GtkImage`, since only it can show a themed `GIcon`). AppKit gets three from `NSImageScaling` and **cover from a real `drawRect:`**, scaling to the larger axis, centring and clipping, because `NSImageScaling` has no cover mode and a thumbnail grid is precisely what wants one. win32 can only do original and stretch (a `STATIC` scales through one style bit), so contain and cover degrade to **original, never stretch**: distortion is the exact thing a fill mode exists to prevent, and the driver's new `"fill"` field reports what was applied. **The default is now stated rather than inherited**: `GtkPicture` defaults to `CONTAIN` and `NSImageView` to `ProportionallyDown`, so an untouched image behaved differently per backend and the driver reported `contain` on Linux against `original` on macOS for the same program. Both now set contain explicitly, and the macOS getter stops reporting `ProportionallyDown` as "original" when it is really contain. Verified 3 passing on AppKit and on a GTK4 build, with all four modes reported identically. Tint and SVG, the other two parts of #16, are not in this change.

- **Regression coverage for the fixed-bar + filling-body layout** (`examples/barfill_demo/` (new), `tests/barfill_demo/spec_barfill_demo.ae` (new, 3 cases), `tests/lib/uidriver.ae` (`wait_root_height_change`), `ci.sh` Phase 5e7, `tests/spec_matrix.sh` suite `barfill`). Closes #5. The reported behaviour no longer reproduces: the surface root is pinned to all four edges of its host in the delegate, so it follows the window, and a row pinned with `height()` keeps that height while a `fill_height()` body absorbs the slack. Measured on AppKit at 460x400 then resized to 460x700: the bar stays 56 both times, a second row with no explicit height also stays 56 rather than ballooning, and the body goes 264 to 564, taking all 300 new pixels. What was missing was any test holding that, which matters here more than usual because the failure mode is not a crash: every widget exists and answers, and only the numbers are wrong, so a widget census sees a healthy tree. The spec asserts the INVARIANT (whatever the root gained, the body gained) rather than the requested pixel count, since a window manager may grant a different size than asked and asserting 700 would test the WM instead of the layout. For the same reason the natural-height row is asserted UNCHANGED across the resize rather than equal to a number: its height is whatever the platform's metrics make it, 56 on AppKit and 34 under GTK4, and pinning either would have been a test of the theme.

- **`on_file_drop(cb)`: files dropped onto the window** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `ui/module.ae`, `examples/filedrop_demo/` (new), `tests/filedrop_demo/spec_filedrop_demo.ae` (new, 3 cases), `ci.sh` Phase 5e8, `tests/spec_matrix.sh` suite `filedrop`). Addresses the part of #17 the issue itself called the minimum, and the case an editor or file manager cannot do without. Internal row-reorder drag already existed (`listbox_reorderable`, real `GtkDragSource`/`GtkDropTarget` on GTK4); accepting a drop FROM ANOTHER APP did not. `NSPasteboardTypeFileURL` on the window's content view (which already spans the whole window and outlives every widget in it, so a drop lands wherever the pointer is rather than only over a chosen control), a `GtkDropTarget` over `GDK_TYPE_FILE_LIST` on the window, and `DragAcceptFiles` + `WM_DROPFILES` on win32, matching the generation of API that file speaks throughout. The paths cross the C ABI newline-separated in one string and the DSL splits them, which keeps the boundary a plain `char*` instead of building an Aether list across it; `cb(paths, count)` hands back the same string array `string_split` produces everywhere else in the tree. The driver route needed **percent-decoding**: the separator is a newline, so without it two paths arrived as one literal string containing `%0A`, which looks exactly like a single file with a strange name and errors nowhere. Verified 3 passing on AppKit and on a GTK4 build. `draggable(handle, payload)`, the outbound half of #17, is not in this change.

- **`draggable(handle, path)`: drag a file OUT of the app** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `ui/module.ae`, `examples/filedrop_demo`, `tests/filedrop_demo/spec_filedrop_demo.ae`). Closes #17, whose other half (`on_file_drop`) landed alongside it. A `GtkDragSource` over a `GFile` on GTK4; on AppKit an `NSDraggingSession` over an `NSURL`, started from a pan recogniser because `beginDraggingSessionWithItems:` is an `NSView` method and so needs no subclass of whatever widget is being dragged. win32 records the payload and the driver can read it, but does not start a real drag: that means OLE `DoDragDrop` with an `IDataObject` and an `IDropSource`, and unlike the folder picker there is no non-COM equivalent to reach for, so it is written down rather than half-done. The driver reports `"drag"` on any widget that has a payload, and omits it otherwise, so an app that never calls `draggable()` sees no change in the JSON. The spec asserts BOTH the source and a control widget beside it: if every widget reported a payload the field would prove nothing about `draggable()` having been called.

- **`image_tint(handle, r, g, b)` / `image_untint(handle)`: recolour a template or symbolic image** (`aether_ui_backend.h`, `aether_ui_macos.m`, `aether_ui_gtk4.c`, `aether_ui_win32.c`, `aether_ui_test_server.c`, `ui/module.ae`, `examples/fileicon_demo`, `tests/fileicon_demo/spec_fileicon_demo.ae`). The tint half of #16, leaving SVG. Only meaningful where the shape carries the meaning and the colour does not, which is what the issue asked for ("for template/symbol images"): a photograph has nothing to tint. macOS marks the image as a template and sets `contentTintColor`, since AppKit only tints template images and setting the colour without that flag is silently ignored; GTK4 sets the CSS colour that a symbolic `GIcon` paints itself with. **win32 has no native equivalent** (recolouring a `STATIC`'s bitmap means compositing a new one through GDI+ on every repaint, a different feature from a style bit), so it applies nothing and `get_tint` reports nothing even after being asked. The driver's `"tint"` field is therefore the EFFECTIVE tint: absent means not tinted, whether because nobody asked or because the backend could not, and the spec branches on the reported backend so win32 is held to "does not claim a tint it cannot do" rather than to a colour. Verified 4 passing on AppKit and on a GTK4 build, both reporting `#337fff` on the tinted icon and nothing on the untinted control beside it.

- **`ui.svg`: an SVG FILE as a widget, drawn rather than decoded** (`ui/svg.ae` (new), `examples/svgimage_demo/` (new), `tests/svgimage_demo/spec_svgimage_demo.ae` (new, 3 cases), `ci.sh` Phase 5e9, `tests/spec_matrix.sh` suite `svgimage`, README). Closes #16 with the tint change before it. `image(path)` hands the file to the platform's image decoder and none of the three decodes SVG dependably: GTK4 might, through whatever pixbuf loaders happen to be installed, and AppKit and Win32 will not, so an SVG asset was unusable or, worse, usable on one machine only. aether-ui already ships a complete SVG stack in `vg`, the one `apps/svg_render_png` matches `rsvg-convert` with, so this routes an SVG through THAT: identical pixels on every backend, no platform decoder, no conversion step, and no new dependency. Kept an **opt-in module** in the shape `ui/icons.ae` established, for the reason that file gives: an app wanting a close glyph should not link the SVG parser, and an app showing SVG assets should not carry the icon vocabulary. `svg_image(path, size)` fits the longer side and lets the other follow the SVG's aspect (square-fitting a 2:1 drawing letterboxes it, which reads as a rendering bug rather than a framing choice); `svg_image_sized(path, w, h)` takes the caller's box instead. The result is a canvas, a drawing rather than a bitmap, so `image_fill` and `image_tint` have nothing to act on. **The canvas has to be pinned**: canvases are created hexpand/vexpand TRUE so a full-window canvas fills, which stretched the 120x60 badge to 340x202 and threw away the aspect computed for it a line earlier, exactly the trap `ui/icons.ae` documents. A file that cannot be read returns handle 0 and makes no widget, because a missing asset is a normal thing to hit.

- **The Win32 backend is now compiled on every change** (`ci.sh` Phase 1d, `.github/workflows/ci.yml` job `win32-crosscheck`, README, LLM.md). Refs #47. Nothing in CI runs Windows, and the workflow says so deliberately rather than soft-failing a job, which is right. The consequence went unnoticed: `aether_ui_win32.c` could be edited and shipped WITHOUT EVER BEING COMPILED, and was, by eight commits in two days. A mingw-w64 cross-compiler closes that for the price of one apt package and about a second per source. It is syntax-only and at the project's own warning level, not `-Wall`: the gate exists to catch code that cannot build, and widening it to style would fail on pre-existing warnings unrelated to whatever is under test. Its own CI job on purpose, since the GTK4 leg's install line carries a warning about being extended casually (adding `gdb` hung it for 45 minutes, twice) and an isolated job cannot take the real gates down with it; it needs no aether toolchain either, because those sources compile against `backend/` and the Windows SDK headers alone. `ci.sh` prints SKIP where no cross-compiler exists rather than passing quietly, since a skipped gate that reads as a green one is how the sources drifted in the first place. Verified by injecting an undeclared symbol into `aether_ui_win32.c`: the check reports the error and fails.

- **Win32: a real keypress now reaches the shortcut registry and the any-key handler** (`aether_ui_win32.c`, `ui/module.ae` comments, README). Refs #47, the first of that issue's three gaps. Every shortcut verb and `window_on_key` already REGISTERED correctly there and fired through the driver route, so specs passed; what was missing was the `WM_KEYDOWN` to combo translation, meaning nothing an actual user typed ever reached them. `w32_key_from_msg` produces both forms the two consumers need: the combo string the registry stores and the driver sends ("Ctrl+R", matched verbatim, so a keystroke and `POST /window/key` end in the same closure), and the bare key name plus modifier bitmask the any-key handler takes. Key names match `aeui_key_name_for_event` on AppKit and `gdk_keyval_name` on GTK4, because an app comparing `k == "BackSpace"` has to see the same string whichever backend delivered it. It runs BEFORE `IsDialogMessageW`, for the reason the canvas path already did: dialog navigation eats Return, Escape and Tab, and a bound `Ctrl+R` must not also be typed into whatever has focus. A bound combo is consumed; an unbound key is offered to the any-key handler and then carries on, so the focused control still receives it. Two things the sentinel had to get right: a modifier key pressed alone is not a keypress (it would fire an any-key handler on every Ctrl on the way to Ctrl+R), and "not a key" is -1 rather than 0, since 0 is the modifier mask an unmodified letter legitimately carries. **Written under the cross-compile gate added alongside**, which caught the declaration-order errors before the push rather than after.

- **Win32: `image_tint` actually tints** (`aether_ui_win32.c`, `ui/module.ae` comment, README, `tests/fileicon_demo/spec_fileicon_demo.ae`). Refs #47, the second of that issue's three gaps. The note left in the code claimed this "means compositing a new bitmap through GDI+ on every repaint, which is a different feature from a style bit", and that framing is what made it look out of reach. It is wrong: **a tint changes only when someone sets one**, so the recolour happens ONCE and the STATIC is handed the result. The image's alpha shape is kept and its colour replaced, which is what a template tint means and what the other two backends do. The untinted original is stashed per handle, so `image_untint` restores the real thing rather than approximating it back, and tinting twice starts from the source instead of stacking. An icon-backed widget (what `file_icon` makes) has no bitmap to recolour, so its colour plane is taken via `GetIconInfo` and the control becomes bitmap-backed, style flipped to match. One defensive detail that would otherwise be invisible: an image whose alpha is entirely zero, which covers every 24bpp source and plenty of opaque 32bpp ones, is treated as fully opaque, because taking that alpha at face value would tint the shape to nothing. The spec no longer branches on the backend: all three are held to reporting the colour, so it fails rather than passing quietly if any of them goes back to merely recording the request.

- **Win32: `draggable` starts a real drag** (`aether_ui_win32.c`, `ui/module.ae` comment, README). Closes #47's third and last gap. An `IDropSource` and a CF_HDROP `IDataObject`, implemented by hand: there is no non-COM route here the way `SHBrowseForFolderW` was for the folder picker. Both are **static singletons with a fixed refcount** rather than heap objects, which is safe precisely because `DoDragDrop` is synchronous: it does not return until the drop or the cancel, so exactly one drag exists at a time and there is nothing to race. That removes the whole class of COM lifetime bug from a path nobody here can run and debug. The drag starts on a mouse MOVE with the button held rather than on the press, because starting on the press would swallow ordinary clicks and a draggable row could never simply be clicked. CF_HDROP is a `DROPFILES` header followed by a DOUBLE-null-terminated path list, and the second terminator is what tells the receiver the list ended; omitting it is the classic way a drop arrives as one path plus garbage. `EnumFormatEtc` is deliberately `E_NOTIMPL`: shell drop targets query CF_HDROP directly rather than enumerating, so an enumerator would exist only to be correct on paper. Verified beyond compiling: a link probe against the real mingw import libraries resolves every COM and shell symbol (`DoDragDrop`, `OleInitialize`, `IID_IDropSource`, `IID_IDataObject`, `SetWindowSubclass`), leaving only the two libaether runtime symbols that have no Windows build on this machine.

- **The Win32 gate links, not just compiles** (`ci.sh` Phase 1d, `.github/workflows/ci.yml`, `tests/win32/link_stub.c` (new), README, LLM.md). Syntax was only half the story: a Windows API declared in a header whose IMPORT LIBRARY is missing compiles perfectly and fails at link, which is invisible to everyone who cannot build on Windows. Proven rather than argued: dropping `-lole32` leaves the syntax check reporting **0 errors** while the link reports `__imp_CoCreateInstance`, `__imp_CoTaskMemFree`, `__imp_CreateStreamOnHGlobal` and `__imp_GetHGlobalFromStream`. The backend reaches into ole32, shell32, comctl32, gdiplus and uxtheme, so that class of mistake is live. The only thing between the check and a real Windows binary is the libaether runtime, which has no Windows build on a Linux or macOS box; `tests/win32/link_stub.c` supplies exactly those two symbols and says what to do when it stops being enough: add the new symbol with the call site that wants it, never disable the check, and never stub a WINDOWS symbol, since an undefined Windows API is the bug this exists to catch and the fix for one of those is a missing `-l` flag.

- **Win32: three defects found by reading back the drag and tint code merged an hour earlier** (`aether_ui_win32.c`). All three are in the paths nothing here can run, which is exactly why they were worth re-reading rather than trusting. (1) The drag gesture kept a `static int pressed` inside a proc SHARED by every draggable widget, so it was global state: press on row A, hold, move over row B, and B started a drag carrying B's file. The user would have grabbed one row and dropped another. It now records WHICH handle was pressed, which is the whole state needed since there is one mouse. (2) Tinting an icon-backed widget leaked the original `HICON`: `DeleteObject` on an icon handle silently does nothing, and the icon was never stashed. (3) Untinting such a widget restored the icon's COLOUR PLANE, not the icon, so it would have come back as an opaque rectangle: an icon carries a mask, which is what gives it its transparent shape. The tint state now keeps both an original bitmap and an original icon, restores the icon with `STM_SETICON` and flips the style back to `SS_ICON`, and never passes an icon handle to `DeleteObject`. Cross-compiles and links clean (0 errors, 0 warnings, 508KB binary).

- **Win32: two more from the second reading, in the key and drag paths** (`aether_ui_win32.c`). (1) Combo matching was exact-string, which was fine while the only producer was the driver sending back what the app had registered. A real keypress is a SECOND producer and has to invent a spelling: an app writes `shortcut("Ctrl+Space")` while the translation emits `"Ctrl+space"` from the key-name table, and `strcmp` would never fire. Comparison is now case-insensitive, which is what GTK4 and macOS already achieve by normalising at registration; doing it at the comparison instead means nothing already stored changes form. (2) The drag held a POINTER into the payload registry for the duration of the drag, and `DoDragDrop` runs its own message loop, so app code executes while a drag is in flight: a timer callback calling `draggable(handle, other)` frees that string and `GetData` reads freed memory. The path is copied for the drag's duration instead, which removes the question rather than reasoning about how likely it is.

- **macOS: a path that is not valid UTF-8 no longer raises** (`aether_ui_macos.m`). `stringWithUTF8String:` returns nil for such bytes and `fileURLWithPath:nil` RAISES, so `file_icon`, `draggable` and `open_file`'s start directory could each take the process down rather than decline. Measured rather than assumed while fixing it: APFS **rejects** a non-UTF-8 filename outright (creating one fails with `EILSEQ`), so this Mac's own filesystem will never produce such a path, and the first draft of this comment claiming "a file manager is exactly where such names turn up" was wrong for the platform. The exposure is the API surface, not the disk: a path from a network share, a config file, or a listing produced on Linux can all be handed to these verbs by an app. All three now convert through `stringWithFileSystemRepresentation:` and return nil harmlessly when even that cannot decode, because an icon that does not appear beats a process that raises.

- **A dropped file whose name contains a NEWLINE is omitted rather than split** (`aether_ui_macos.m`, `aether_ui_gtk4.c`, `ui/module.ae`). A flaw in the ABI chosen for `on_file_drop`: the paths cross the C boundary newline-separated, and a newline is a legal character in a filename. Measured rather than assumed: APFS accepts `two\nlines.txt` without complaint, so this is not a Linux-only curiosity. Such a path was being delivered as TWO strings, neither of which names a file that exists, and an app would act on both: for a file manager that means operating on the wrong path, which is worse than not seeing the file at all. Both backends now drop such a path from the batch, giving fewer paths but every one of them real. **The limitation is stated in the DSL comment rather than papered over**, because it cannot be fixed within this ABI: the boundary carries NUL-terminated strings, so there is no separator that a path can never contain. Fixing it properly would mean changing the callback shape, which is a bigger decision than this change.

- **GTK4: an outbound drag reads the CURRENT file, and stops dangling** (`aether_ui_gtk4.c`). The drag source captured the payload string when it was armed and kept it as the handler's user data. That was wrong twice over. Calling `draggable()` again with a new path runs the `g_object_set_data_full` destructor, which FREES the captured string, so the next drag read freed memory. And even before any free, the handler would have offered the FIRST path forever, so a recycled list row that rebinds its file, which is exactly the shape `set_file_icon` exists for, would have handed over the wrong one. The handler now reads the live payload off the widget through `gtk_event_controller_get_widget`. NB the driver's `drag` field reads the same widget data directly, so a driver-level spec could not have caught either half: this is only observable in a real drag, which is why it needed reading rather than running.
- **macOS: tinting stops mutating a SHARED icon, and survives a rebind** (`aether_ui_macos.m`, `examples/fileicon_demo`, `tests/fileicon_demo/spec_fileicon_demo.ae`). Two defects at the seam between `image_tint` and `set_file_icon`, both in the recycled-row case the pair exists for. (1) `setTemplate:YES` was applied to the image `NSWorkspace` returned, and NSWorkspace hands out CACHED, SHARED `NSImage`s per file type: tinting one row turned that icon into a template everywhere else in the app, so unrelated rows showing the same file type changed with it. A private copy is marked instead. (2) A tint lives on the VIEW while the template flag lives on the IMAGE, so `set_file_icon` left the view still tinted and the new image not a template, and `get_tint` reported a colour the widget had stopped showing. The rebind now carries the flag onto the new image. **Neither half is observable through the driver**, which reads `contentTintColor` off the view and so answers the same either way; the new spec case asserts what it can (the tint is not cleared outright) and says in its own comment where its sight ends.

- **macOS: a `cover` image honours its tint instead of silently dropping it** (`aether_ui_macos.m`, `ui/module.ae`). An interaction between two features added separately in the same session. AppKit applies `contentTintColor` when IT draws a template image; the cover path draws the image itself with `drawInRect:`, so the tint was skipped while `get_tint` went on reporting it: the widget claimed a tint it was not showing. The cover path now fills `SourceIn` over what it just drew, which keeps that alpha and replaces its colour, reaching the same result by hand. Also documents what the combination does on each backend, because it is not uniform and cannot be: on GTK4 a tint is the CSS colour of a symbolic `GIcon`, which only a `GtkImage` shows, while content-fit belongs to `GtkPicture`, and one widget is not both, so `get_tint` reports none there and the difference is visible rather than silent.

### Notes

- The shared registry layer (`aether_ui_system_extras.{h,c}`) is cross-platform C with no platform deps. When real native tray/notification backends land per-platform, the only hook they need is to call `aether_ui_tray_emit_click(id)` / `_menu_activate(id, label)` / `_notif_emit_click(id)` from the OS-delivered event handler — the DSL surface and driver routes don't change.
- A pre-existing menu-item side-store (`aether_ui_menu_item_record`) was added to the menu paths in all three backends so the AetherUIDriver's `/tray/{id}/menu/activate` route can resolve a label → closure across backends, including the still-stubbed GTK4 menu path.
