# Aether UI for Aether

Port of the [Perry](https://github.com/PerryTS/perry) UI framework to Aether.
Declarative widget DSL backed by GTK4 (Linux and FreeBSD), AppKit (macOS),
and a native Win32 backend (Windows) — the three backend implementations
share the same ABI declared in `backend/aether_ui_backend.h`. Uses Aether's
trailing-block builder pattern.

## Credits

This module is a from-scratch Aether + C rewrite of the aether-ui Rust crates
from the [Perry project](https://github.com/PerryTS/perry) by the Perry
contributors. The Rust implementations (`aether-ui-gtk4`, `aether-ui-macos`, and
the core `aether-ui` crate) were used as reference for architecture, widget
API design, reactive state bindings, and platform-specific GTK4/AppKit
patterns. Based on commit
[`7f1e3f9`](https://github.com/PerryTS/perry/commit/7f1e3f979832c33d2da79970ea62bc1b74c2e31a)
of the `main` branch.

Portions Copyright (c) 2026 Perry Contributors collectively, and portions Copyright (c) 2026 Aether Contributors collectively. MIT License.

### Apps built on other people's ideas

Some apps under `apps/` port or borrow from existing projects. Each
carries its own `NOTICE` (and the upstream licence verbatim) beside its
source; the summary:

- **Maerkdown** (`apps/maerkdown`) — the word-as-widget markdown editor.
  Its extended inline syntax (`++insertion++`, `||spoiler||`,
  `==highlight==`, `^superscript^`, `~subscript~`) is taken from the
  [Extended Markdown Syntax](https://github.com/kotaindah55/extended-markdown-syntax)
  plugin for Obsidian by Kotaindah55 (Sheva Ihza),
  [MIT](https://github.com/kotaindah55/extended-markdown-syntax/blob/main/LICENSE).
  The delimiters and their meanings come from that project's documented
  rules; no code was copied, and the parser is an independent
  implementation over this editor's own document model. Its escapes and
  coloured highlights follow the rules of that plugin's fork,
  [Markdown Syntax Kit](https://github.com/Soizo/markdown-syntax-kit),
  maintained by soizo, MIT under the same copyright.
- **Font Picker** (`apps/font_picker`) — a rule-for-rule port of
  [Javascript Font Picker](https://www.jsfontpicker.com/), MIT, portions
  Copyright (c) 2024-2025 Zygomatic.
- **Falling Blocks** (`apps/falling_blocks`) — derived from
  [fallingblocks](https://github.com/SanderKlootwijk/fallingblocks) and
  therefore **GPL-3.0**, unlike the rest of this repository. See the
  header in that app's source before distributing binaries built from it.

### Toolkit code from other projects

- **The command palette's ranking** (`palette_score` in `ui/module.ae`) is a
  port of the fuzzy matcher in [TokitoUI](https://tokito.dev)'s
  `src/components/overlays/command.rs`, MIT, Copyright (c) 2026 TokitoAI; its
  licence is reproduced verbatim in `ui/LICENSE-tokito-ui`. The palette
  itself (`command_palette`) follows TokitoUI's `CommandDialog`.
  `docs/design/toolkit-envy.md` Round 7 lists what else was read there.
- **Placement beside an anchor** (`aether_ui_place_impl` in
  `backend/aether_ui_system_extras.c`, behind `place` and `overlay_beside`)
  is a port of TokitoUI's `src/components/overlays/engine/placement.rs`,
  same licence and file.
- **Three pure helpers**, `ui/pagination.ae` (`pagination_range`),
  `ui/avatar.ae` (`initials`, `avatar_color` and its palette) and
  `ui/civildate.ae` (`CivilDate`, itself Howard Hinnant's civil-date
  algorithms), are ports of TokitoUI's `layout/pagination.rs`,
  `actions/avatar.rs` and `overlays/date.rs`, same licence and file. Their
  tests take the expected values from TokitoUI's own tests.
- **Motion tracks, form rules, keyed background work, and a colour
  scheme derived and checked for contrast** (`ui/motion.ae`,
  `ui/formrules.ae`, `ui/contrast.ae`, and `background_keyed`,
  `scheme_derive` and `scheme_contrast_issues` in `ui/module.ae`) are ports
  of, or follow the rules of, moi's `motion.sls`, `moi-forms`, `async.sls`
  and `theme.sls` (github.com/moi-meta/moi, MIT, Copyright (c) 2026
  Mohammadreza Hajianpour; `ui/LICENSE-moi`). The motion and contrast tests
  take their expected values from moi's own code, run in its Scheme.
- **The month a calendar shows, and where its keys go** (`ui/month.ae`, which
  `ui/datefield.ae` draws) is Schevana's `sch_month` (MIT, Copyright (c) 2026
  Pavel Uvarov; `ui/LICENSE-schevana`).
- **Where a board's cards lie and land** (`ui/lanes.ae`, which `ui/board.ae`
  stands on) is Schevana's `sch_lanes` (MIT, Copyright (c) 2026 Pavel Uvarov;
  `ui/LICENSE-schevana`).
- **27 of the icons** (`ui/icons.ae`, `ICON_ADD` to `ICON_TRASH`) are
  moi-icons 0.5.0 (MIT, Copyright (c) 2026 Mohammadreza Hajianpour;
  `ui/LICENSE-moi`), made into path data on a 24 by 24 grid by moi's ports.
- **The toolbar's keyboard rules, keycaps, quiet surfaces and the inline
  notice** (`toolbar`, `kbd`, `quiet_surfaces`, and a recipe in
  `docs/guide/by-task.md`) follow TokitoUI's `layout/toolbar.rs`,
  `actions/kbd.rs`, `Tokens::with_quiet_surfaces` and `feedback/notice.rs`;
  the design only, and the quiet edge colours, no code was taken.
- **The number field's contract** (`numberfield`: typed text is the field's
  own until committed) follows TokitoUI's `number_input`; the design only,
  no code was taken.
- **`ui/mdtext.ae` and `ui/markdown.ae` are not a port.** They were written
  for Grove, a file explorer in Aether, and are under this repository's
  licence. They share no code with Maerkdown's `mdown.ae`, and read none of
  the extended syntax it takes from Kotaindah55's plugin (above). What they
  read is ordinary Markdown, with GitHub's tables, tick boxes and `~~`.

## Quick start

### Linux (GTK4)

```bash
sudo apt install libgtk-4-dev   # Debian/Ubuntu
./build.sh examples/counter/counter.ae
./build/counter
```

The floor is GTK 4.6 / GLib 2.72 (Ubuntu 22.04). On GTK < 4.8 two things
degrade: `image_fill` can only keep or ignore aspect ratio (original and
cover apply, and report, as contain), and a chrome-drawn toggle keeps its
native face because a 4.6 check button has no child slot.

### FreeBSD / GhostBSD (GTK4)

Same GTK4 backend as Linux; `build.sh` detects FreeBSD and uses clang.

```bash
sudo pkg install gtk4 pkgconf   # ensure a zlib.pc exists for freetype2 -> zlib
./build.sh examples/counter/counter.ae
./build/counter
```

`tests/spec_matrix.sh` needs no display of its own — on FreeBSD it starts a
private Xvfb (`pkg install xorg-vfbserver`), unprivileged, and any pre-set
`$DISPLAY` is respected instead.

### macOS (AppKit)

```bash
./build.sh examples/counter/counter.ae
./build/counter
```

### Windows (native Win32)

Build from an MSYS2 MinGW64 shell (no extra dev libraries — USER32, GDI+
and Common Controls ship with Windows itself):

```bash
./build.sh examples/counter/counter.ae
./build/counter.exe
```

The C-level suites build through the same script (a `.c` source links against
the platform backend directly), and run headless:

```bash
# widget + driver smoke suite for the current backend
./build.sh tests/test_widgets.c test_widgets && AETHER_UI_HEADLESS=1 ./build/test_widgets

# microbenchmarks, CSV to stdout
./build.sh benchmarks/bench_widgets.c bench_widgets && AETHER_UI_HEADLESS=1 ./build/bench_widgets
```

The whole pipeline, the way CI runs it:

```bash
./ci.sh                  # build everything, smoke-launch, run every driver spec
./tests/spec_matrix.sh   # just the AetherUIDriver specs
```

`ci.sh` also cross-compiles AND LINKS the Win32 backend when a mingw-w64
compiler is present (`brew install mingw-w64`, or `apt install
gcc-mingw-w64-x86-64`), and says SKIP when there is none. The link half is not
redundant: a Windows API declared in a header whose import library is missing
compiles perfectly and fails at link, so dropping `-lole32` leaves the syntax
check at zero errors while the link reports `__imp_CoCreateInstance`.

That is not a substitute for running on Windows, which nothing here does; it
is what stops the one backend nobody can execute from being edited blind.

See [docs/design/win32-gdiplus-renderer.md](docs/design/win32-gdiplus-renderer.md)
for the Win32 rendering model, and [docs/README.md](docs/README.md) for the
rest of the design notes.

### Using aether-ui from your own build

`import ui` brings its native backend with it, as `import contrib.sqlite`
brings SQLite: [`ui/module.ae`](ui/module.ae) names the backend's sources,
frameworks, libraries and pkg-config packages for each target. A plain
`ae build` needs nothing but the path to this checkout:

```sh
ae build app.ae --lib ../aether-ui -o app                            # release
ae build app.ae --lib ../aether-ui -DAETHER_UI_WITH_DRIVER -o app    # test build, with the AetherUIDriver
```

No `aether.toml`, no `--extra`, no flags query. `--target` picks the target's
backend (`--target=aarch64-linux-android` gets the Android one, as
[`tools/android-apk.sh`](tools/android-apk.sh) uses it). On Linux and FreeBSD
the build fails at once, naming the package, when pkg-config cannot find gtk4
or epoxy; libnotify is used when it is there. This needs Aether 0.1007.0 or
later, which an older one cannot compile `import ui` without.

An app built with aeb gets the same: aeb compiles the module's sources, and
`build_support.aetherui`'s `ui_backend` adds the compile flags aeb does not
read from the module yet. `AETHER_UI_WITH_DRIVER=1` in the environment is
aeb's driver switch.

A build that runs `aetherc` and the C compiler itself, as `./build.sh` does,
asks [`tools/ui-flags`](tools/ui-flags) for the same lists (`--sources
[--driver]`, `--cflags`, `--libs`). Don't pass those sources to `ae build`
as `--extra` as well: `import ui` already compiles them, and the link would
find every backend symbol twice.

Aether: the floor is `MIN_AE` in [`bootstrap.sh`](bootstrap.sh) (0.1007.0), and
CI verifies against `AETHER_REF` in
[`.github/workflows/ci.yml`](.github/workflows/ci.yml) (v0.1007.0 when this
was written; the file is the answer).

## DSL with Scope

Aether UI is a **"DSL with Scope"** — Matz's own name (he coined it when
asked to name the pattern) for the builder-block style: nested blocks that
describe structure declaratively while keeping full imperative power, with an
*implicit receiver* so children wire to their parent without explicit
plumbing. It runs in the Smalltalk-blocks / Ruby-Shoes / Groovy-SwingBuilder /
Kotlin-Compose / SwiftUI lineage — and, unlike a markup format, the blocks are
**executed code**, not parsed into a DOM for some later actioning. See
[Paul Hammant's "That Ruby and Groovy Language Feature"](https://paulhammant.com/2024/02/14/that-ruby-and-groovy-language-feature.html)
for the full tour, and Aether's own
[`docs/closures-and-builder-dsl.md`](https://github.com/aether-lang-org/aether/blob/main/docs/closures-and-builder-dsl.md)
for the mechanism (trailing blocks, the `_ctx` implicit-receiver convention,
and `builder … with` "configure then execute").

A UI is opened inside a **surface** scope. The surface's *kind* decides its
lifecycle (see [Surfaces](#surfaces-window--render_to--record) below):

```aether
import ui

main() {
    counter = ui.ui_state(0)

    ui.window("My App", 400, 200) {
        root = ui.vstack(10) {
            ui.text("Hello World")
            ui.text_bound(counter, "Count: ", "")
            ui.hstack(5) {
                ui.btn("+1") callback {
                    ui.ui_set(counter, ui.ui_get(counter) + 1)
                }
                ui.btn("-1") callback {
                    ui.ui_set(counter, ui.ui_get(counter) - 1)
                }
            }
        }
        _ci = ui.content_inset(root)   // the standard 12px window gutter
    }
}
```

The `window(…) { … }` block builds the tree, then — because it's a `builder`
function whose body runs *after* the block — opens the window and runs the
event loop. No trailing `app_run(root)`: the surface *is* the entry point.
`content_inset(root)` is the one line that keeps the content off the window's
frame; it is opt-in, because a container's geometry is a contract apps read
(`on_layout`, pointer mapping), so nothing insets a window behind your back.

The in-block words (`weight(1)`, `width(72)`, `bg_color(...)`,
`cells() callback`, …) and their handle forms are tabled in
[docs/guide/dsl-with-scope.md](docs/guide/dsl-with-scope.md), with the shape
to write and the one not to.

## Surfaces (window / render_to / record)

A **surface** is the ambient destination a widget/drawing block populates.
The kind decides lifecycle:

| Surface | Lifecycle | What it is |
|---------|-----------|------------|
| `window(title, w, h) { … }` | **lived** — runs the event loop, ends on window close | An on-screen interactive window. Absorbs the old `app_run`. |
| `render_to(target, w, h) { … }` | **bounded** — one render pass, returns | Draw into a target: pixel buffer, PNG, PDF, **paper**. No event loop. |
| `record(w, h) { … }` | **bounded** — captures, returns | A test/recording surface — inspect what was built. No event loop. |
| `window_run(title, w, h, root)` | lived | Explicit-root variant of `window` for trees built imperatively (e.g. a `root_grid` whose cells are `grid_place`'d in). |

Interactive verbs (`onclick`, `onhover`) used inside a **bounded** surface are
*diagnostic-inert*: they render but the handler never fires (there's no event
loop to deliver to). The diagnostic is **collected on the surface** by default
(read it with `surface_diagnostics(handle)`); routing it to stderr or a hard
fail is an explicit opt-in, never the default — the framework never writes to
a stream you didn't ask it to.

**Inside a surface block, use the context-attaching layout verbs** (`vstack`,
`hstack`, `zstack`, …) — **not** the `root_*` variants (`root_vstack`,
`root_hstack`). The `root_*` verbs are *detached*: they take no builder context
and so don't attach to the enclosing surface, leaving you with a window that
maps but renders blank. The `root_*` forms exist only for the explicit-root
`window_run(title, w, h, root)` path, where you build the tree imperatively and
hand the root in. Inside `window {…}` / `render_to {…}` / `record {…}`, always
`vstack` (which the compiler auto-parents to the surface via the `_ctx`
convention).

Why three verbs instead of one `app_run`? Because `app_run` welded together
three jobs — create the window, mount the tree, run the loop — and forced that
*lived* shape onto every program. Most surfaces aren't lived: a render-to-PNG,
a print-to-paper, a headless test needs no loop and ends by reaching `}`. Only
a live window has "a life of its own" that ends on an external event, so only
`window` carries the loop.

## Widgets available

| Widget      | Aether function                                       | GTK4               | AppKit                  | Win32                      |
|-------------|-------------------------------------------------------|--------------------|-------------------------|----------------------------|
| Text        | `ui.text("label")`                             | GtkLabel           | NSTextField (label)     | STATIC                     |
| Mixed text  | `ui.richtext(300) { span("12 files", "bold") span_link("the log", url) }` | GtkLabel (markup) | NSTextField (attributed) | RichEdit, read only |
| Button      | `ui.button("label") callback { }`              | GtkButton          | NSButton                | BUTTON (BS_PUSHBUTTON)     |
| VStack      | `ui.vstack(spacing) { children }`              | GtkBox vertical    | NSStackView vertical    | AetherUIStack (custom)     |
| HStack      | `ui.hstack(spacing) { children }`              | GtkBox horizontal  | NSStackView horizontal  | AetherUIStack (custom)     |
| Spacer      | `ui.spacer()`                                  | Expanding GtkBox   | NSView flex filler      | flex placeholder           |
| Divider     | `ui.divider()`                                 | GtkSeparator       | NSBox separator         | GDI line (custom class)    |
| Toolbar     | `ui.toolbar("label") { btn(…) … }` (one Tab stop, arrows) | GtkBox, role toolbar | NSStackView, AXToolbar | AetherUIStack, ROLE_SYSTEM_TOOLBAR |
| Kbd         | `ui.kbd("Primary+K")` (keycaps)                | GtkBox of labels   | NSStackView of labels   | AetherUIStack of STATICs   |
| TextField   | `ui.textfield("hint") callback \|val\| { }`    | GtkEntry           | NSTextField             | EDIT                       |
| SecureField | `ui.securefield("hint") callback \|val\| { }`  | GtkPasswordEntry   | NSSecureTextField       | EDIT (ES_PASSWORD)         |
| Toggle      | `ui.toggle("label") callback \|active\| { }`   | GtkCheckButton     | NSButton (switch)       | BUTTON (BS_AUTOCHECKBOX)   |
| Slider      | `ui.slider(min, max, init) callback \|val\|`   | GtkScale           | NSSlider                | TRACKBAR (comctl32)        |
| NumberField | `ui.numberfield(min, max, step, v) callback \|v\|` (on commit only) | GtkSpinButton | NSTextField + NSStepper | EDIT + UPDOWN (comctl32) |
| Picker      | `ui.picker() callback \|idx\| { }`             | GtkDropDown        | NSPopUpButton           | COMBOBOX (CBS_DROPDOWNLIST)|
| TextArea    | `ui.textarea("hint") callback \|val\| { }`     | GtkTextView        | NSTextView              | EDIT (ES_MULTILINE)        |
| ProgressBar | `ui.progressbar(0.75)`                         | GtkProgressBar     | NSProgressIndicator     | PROGRESS (comctl32)        |
| ScrollView  | `ui.scrollview() { children }`                 | GtkScrolledWindow  | NSScrollView            | AetherUIStack + WS_VSCROLL |
| Grid        | `grid(cols, rspace, cspace) { ... }` (children fill it row by row; `equal_cells()` for a keypad), or `ui.root_grid(...)` + `grid_place(...)` | GtkGrid   | NSGridView              | AetherUIGrid (custom)      |
| Menu bar    | `ui.menu_bar()` + `menu()` + `menu_item()`     | GMenu / GActionMap | NSMenu                  | HMENU (CreateMenu/SetMenu) |
| GPU view    | `ui.gpuview_create(w, h)` (#92)                | GtkGLArea          | NSOpenGLView            | not yet (reports 0)        |
| Native view | `ui.native_view(w, h)` (#193)                  | not here: frame view | NSView with a CAMetalLayer | child HWND, handle handed to the app |
| Frame view  | `ui.frame_view(w, h)`                          | an engine's shared GPU images, drawn with no copy | not here: native view | not here: native view |
| Tabs        | `ui.tabs() { tab("title") { … } }`, `tab_remove`, `tab_move`, `tab_set_title` | GtkStackSwitcher + GtkStack | NSTabView      | button strip over a page zstack |
| SplitView   | `ui.splitview("h") { pane1 pane2 }`            | GtkPaned           | NSSplitView             | own divider band, mouse-capture drag |
| ListBox     | `ui.listbox(spacing) callback \|item, i, row\|` | composed from a stack of rows, identical on all backends |||
| Table       | `ui.table(cols) callback \|item, col\|`        | composed on a ListBox, identical on all backends |||
| Tree        | `ui.tree(roots)`                               | composed on a ListBox, identical on all backends |||
| VList       | `ui.vlist("v", rows, \|item, i, parent\| { })`  | GtkListView        | NSTableView             | composed window (no native list) |


### Native view — an engine presents into a panel

`gpuview` hands back a GL context the toolkit owns and presents for you.
A **native view** hands back the window and gets out of the way, which is what
an engine holding its own device, queue and swapchain needs: the panel's
platform handle goes to the app, which makes a Vulkan surface
(`VK_KHR_win32_surface`) or a D3D swap chain from it and presents straight
into the panel, with the toolkit's own menus, inspectors and gizmo canvas
around and over it.

```aether
if ui.native_view_available() == 1 {
    view = ui.native_view(880, 620)
    ui.on_native_view_realize(view) callback |w: int, h: int| {
        engine_attach(ui.native_view_handle(view), w, h)   // make the swapchain
    }
    ui.on_native_view_resize(view) callback |w: int, h: int| {
        engine_resize(w, h)                                // remake it
    }
}
```

**Ask `native_view_available()` first**, as with `gpuview`: Windows, macOS and
Android answer 1; GTK4 answers 0, and there a frame view takes the engine's
finished frames; iOS answers 0 and has neither yet. `native_view_kind()` says what the handle is, because an engine
has to know what to pass to its platform surface call.

**Draw over it with a canvas.** In a `zstack`, a canvas after the view is clear
where nothing is drawn, half-clear drawing is blended over the engine's picture,
and it takes the pointer. Such panels can overlap, be moved (`zstack_place`) and
be raised (`zstack_raise`): `examples/enginepanel_demo`. On Windows this needs a
manifest that names Windows 8 or later, which Aether's own does from 0.1038.0;
without one the canvas is opaque and hides the picture.

**Take the handle in the realize hook, not after `native_view()`.** There is
no window to present into until the layout has placed one; realize fires on
the UI thread the moment there is, with the size in PIXELS.

**The panel is the app's ground until you take the handle, and yours after.**
Nothing of the toolkit's touches those pixels once an engine owns them — a
frame of ours between the engine's would be a flash — so a view whose owner
never presents stays as it was. ae3d's editor on Windows was rendering to a
framebuffer of its own, reading it back and blitting it into a canvas: 41 fps
for a scene its own window runs at 140 (#193, ae3d#374).

### GPU viewport

`gpuview` is a widget that owns a real GL context, so a hardware-rendered
viewport can sit inside ordinary native chrome instead of living in its own
GLFW window with no panels, menus or dialogs around it.

```aether
if ui.gpuview_available() == 1 {
    gpu = ui.gpuview_create(640, 480)
    ui.gpuview_on_resize(gpu) callback |w: int, h: int| {
        glViewport(0, 0, w, h)          // PIXELS, not points
    }
    ui.gpuview_on_render(gpu) callback |dt: float| {
        glClearColor(0.0, 1.0, 0.0, 1.0)
        glClear(GL_COLOR_BUFFER_BIT)    // draw only; the backend presents
    }
}
```

Three things are worth knowing before you write the renderer.

**Ask `gpuview_available()` first.** It answers for this backend and this
display: AppKit and GTK4 host a context, win32 and UIKit do not yet, and a
headless machine with no GL device answers 0 even on a backend that can. An app
that checks falls back to its software path instead of showing a rectangle that
never draws.

**GL takes 32-bit floats, and Aether's `float` is a C `double`.** An extern
declared with `float` pushes the wrong width, and `glClearColor` then receives
values it reads as zero, which looks exactly like a renderer that never ran.
Declare them `f32`:

```aether
extern glClearColor(r: f32, g: f32, b: f32, a: f32)
```

**Your renderer links GL, the toolkit does not link it for you.** `gpuview`
hands an app a context; it does not put a GL dependency on every app that never
touches one. On macOS the framework is already there for the backend's own use;
elsewhere the app asks for it in its `.build.ae`:

```aether
if string.equals(platform(), "darwin") == 0 {
    link_flag("-lGL")
}
```

**Resize gives you PIXELS, not points.** Passing points to `glViewport` renders
a HiDPI viewport into the bottom-left quarter of itself.

`gpuview_read_pixel(gpu, x, y)` returns one rendered pixel as `0xRRGGBBAA`,
read back off the GPU, and the driver exposes the same thing at
`GET /gpuview/{id}/pixel?x=&y=`. That is how `spec_gpuview_demo` asserts the
GPU drew what was asked rather than only that the widget exists, with no window
on screen.

## Presentation, keys and drops

Setters and handlers that control how existing widgets behave. Each names the
platform mechanism, and where a platform cannot do something it is said here
rather than left to be discovered: the driver reports the mode that was
actually applied, never the one that was requested.

```aether
ui.text_truncate(label, "middle")     // none | head | middle | tail
ui.image_fill(pic, "cover")           // original | contain | cover | stretch
ui.image_tint(icon, 0.2, 0.5, 1.0)    // recolour a template/symbolic image
icon = ui.file_icon("/some/path")     // the OS icon for that KIND of file
ui.set_file_icon(icon, "other.md")    // rebind a live icon widget
dir  = ui.pick_folder("New file in", "")   // native folder chooser
```

| Verb | GTK4 | AppKit | Win32 |
|------|------|--------|-------|
| `text_truncate(h, mode)` | `PangoEllipsizeMode` | `NSLineBreakByTruncating*` | `SS_ENDELLIPSIS` / `SS_PATHELLIPSIS`; **no head ellipsis, so head applies as tail** |
| `image_fill(h, mode)` | `GtkPicture` content-fit | `NSImageScaling`, cover drawn directly | one style bit only; **contain and cover apply as original, never stretch** |
| `image_tint(h, r, g, b)` / `image_untint(h)` | CSS colour of a symbolic `GIcon` | template image + `contentTintColor` | bitmap recoloured once, original kept for untint |
| `file_icon(path)` / `set_file_icon(h, path)` | `GIcon` from the content type | `NSWorkspace iconForFile` | `SHGetFileInfoW` |
| `pick_folder(title, start_dir)` | `SELECT_FOLDER` chooser | `NSOpenPanel` (directories) | `SHBrowseForFolderW` |
| `window_on_close(win, cb)`, `window_on_resize(win, cb)` | `destroy`, the surface's `layout` | `windowWillClose:`, `windowDidResize:` | `WM_DESTROY`, `WM_SIZE` |
| `window_minimize` / `_maximize` / `_fullscreen` / `_restore`, `window_state(win)` | `GtkWindow`, `GdkToplevelState` | `NSWindow` | `ShowWindow`; full screen is the window without its frame |
| `window_min_size(win, w, h)`, `window_keep_on_top(win, on)` | a size request; not kept on top (GTK 4 has no way) | constraints; the floating level | `WM_GETMINMAXINFO`; `HWND_TOPMOST` |
| `keep_screen_on(on)`, `screen_kept_on()` | `gtk_application_inhibit` | an `NSProcessInfo` activity | `SetThreadExecutionState` |
| `battery_level()`, `plugged_in()` | `/sys/class/power_supply` | IOKit's power sources | `GetSystemPowerStatus` |
| `haptic(kind)` | none, and it says so | `NSHapticFeedbackManager` | none, and it says so |
| `window_on_key(cb)` / `on_key(widget, cb)` | BUBBLE-phase key controller | `NSEvent` local monitor | `WM_KEYDOWN` translated ahead of `IsDialogMessageW` |
| `on_file_drop(cb)` | `GtkDropTarget` over `GDK_TYPE_FILE_LIST` | `NSPasteboardTypeFileURL` | `DragAcceptFiles` + `WM_DROPFILES` |
| `draggable(h, path)` | `GtkDragSource` over a `GFile` | `NSDraggingSession` over an `NSURL` | OLE `DoDragDrop` offering `CF_HDROP` |
| `reorderable(stack, cb)` | `GtkDragSource` + `GtkDropTargetAsync` on the stack, a private mime type | `NSDraggingSession` from a pan recogniser on the stack, a private pasteboard type | a `WH_MOUSE` thread hook and mouse capture on the stack |
| `print_pdf(path, title)` | `GtkPrintUnixDialog`, the file sent as it is by a `GtkPrintJob` | `NSPrintOperation` over a view drawing the file's pages (`CGPDFDocument`) | the file's `print` verb (`ShellExecuteW`) |

`open_file(title, start_dir)`, `save_file(title, name)` and `pick_folder` are
native modals, so under `AETHER_UI_HEADLESS` none of them opens: each takes
the next answer a spec queued for its kind with the driver's
`POST /prompts/answer?kind=open|save|folder&value=<path>` (FIFO per kind),
and returns `""` (cancel) when none is queued. `open_file_types` and
`save_file_types` are the same dialogs told which files to offer, as
`"Pictures: png jpg | Text: txt md | All files: *"`, and `open_files` lets
several be chosen and returns a `string[]` (queue its answer with a newline
between the paths). `alert` does not block either.
`GET /prompts` lists every dialog the app asked for, in order, with its
title, start folder or default name (an alert's message), the types it
offered, and the answer it got. `open_url(url)` under
`AETHER_UI_HEADLESS` does not hand the URL to the OS at all, so a spec that
clicks a link never launches a browser; it is recorded instead, and the
driver's `GET /opened_urls` lists every URL asked for, in order. `print_pdf` under
a test (headless, or the driver armed) shows no print dialog either: the
request is recorded, and `GET /printed` lists each as `{title, path}`. On
UIKit it is `UIPrintInteractionController`; on Android, `PrintManager`'s
dialog over the shim's `AetherPrint`, a `PrintDocumentAdapter` that hands
the print service the file's bytes.

### Keys, and why there are two kinds

`shortcut("Ctrl+R")` and friends answer *"was THIS combo pressed"*.
`window_on_key` answers *"what was pressed"*, which is what type-ahead needs
and what no number of registered shortcuts can express. The any-key handler
fires only when no shortcut consumed the key, so accelerators keep priority,
and it never swallows the key, so whatever has focus still receives it.

A combo is modifiers and a key joined by `+`: `Ctrl` (`Control`), `Shift`,
`Alt` (`Option`), `Cmd` (`Command`, `Super`, `Meta`, `Win`), and
**`Primary`** (`Mod`), the platform's own accelerator key in the sense of
GTK's `<Primary>`: Command on macOS and iOS, Control elsewhere. Case and order
do not matter, and every platform reads the same words. The key is a character
(`S`, `/`, `[`), F1 to F35, or a name: `Left`, `Return`, `Escape`, `Tab`,
`Space`, `Backspace`, `Delete`, `Insert`, `Home`, `End`, `Page Up`,
`Page Down`, or GDK's for a symbol (`comma`). A symbol typed with Shift may be
written either way, `Ctrl+?` or `Ctrl+Shift+/`. A combo that cannot be
understood is refused with a line on stderr:
`aether-ui: shortcut("Ctrl+Foo"): there is no key called "Foo", so no key will
run it`. `Ctrl` always means the Control key itself. Write
`Primary+S` for the keys a user expects under their platform's accelerator, and
`Ctrl` only where Control is meant (`Cmd+S` off a Mac is the Windows key and
S, and says so once on stderr); `enable_undo_shortcuts()` registers
`Primary+Z` and `Primary+Shift+Z`, so undo is ⌘Z on a Mac. Menus display
`Primary` as the key it resolves to.

`widget_shortcut(w, combo, cb)` and `on_key(w, cb)` are scoped to focus being
on `w` **or anywhere inside it**, so a container can own a key for all of its
children.

```aether
ui.shortcut("Ctrl+R") callback { reload() }          // a bound combo
ui.shortcut("Primary+S") callback { save() }         // ⌘S on a Mac, Ctrl+S elsewhere
ui.window_on_key(|k: string, m: int| {               // anything at all
    if k == "BackSpace" { go_up() }
})
ui.on_file_drop(|paths: ptr, n: int| {               // files from another app
    first = string.string_array_get(paths, 0)
})
ui.draggable(row, "/home/me/notes.md")               // drag a file OUT
ui.reorderable(ui.each_parent(tabs)) callback |from: int, to: int| {
    move_sheet(from, to)                             // then each_update(tabs, ...)
}
```

`reorderable(stack, cb)` lets the children of an hstack or vstack be
dragged among themselves, in the app: press on a child (a press and release
still clicks it), move with the button held and it lifts; a bar shows the
gap it would land in; let go and `cb(from, to)` runs with the child's index
and the index it would have after the move. The toolkit moves nothing: the
app runs its own command and rebuilds the row, so undo and scripts stay the
one path. UIKit uses `UIDragInteraction`/`UIDropInteraction`, Android its
own drag and drop from a long press. The driver's `POST /widget/{child}/drag`
plays the gesture through the stack's own gap rule, and `/widget/{stack}`
reports `"reorderable": true`.

### SVG assets

`image(path)` hands the file to the platform's image decoder, and none of the
three decodes SVG dependably. aether-ui already ships a complete SVG stack in
`vg` (the one `apps/svg_render_png` matches `rsvg-convert` with), so `ui.svg`
routes an SVG through that instead: identical pixels on every backend, no
platform decoder, no conversion step.

```aether
import ui.svg (svg_image, svg_image_sized)

svg_image("assets/logo.svg", 64)          // longer side 64, aspect kept
svg_image_sized("assets/logo.svg", 80, 24) // exact box, aspect ignored
```

Opt-in like `ui.icons`, and for the same reason: an app showing SVG assets
should not have to link the icon vocabulary, and an app that wants a close
glyph should not link the SVG parser. The result is a canvas (a drawing), not
a bitmap, so `image_fill` and `image_tint` have nothing to act on; size it at
the call. A file that cannot be read returns handle 0 rather than taking the
window down.

### SVG icons in a scene, in one colour

```aether
save = icon_open("<svg viewBox=\"0 0 24 24\">...</svg>")   // once, from the SVG's text

vg(view_box(0, 0, 300, 200), 300, 200) {
    icon(save, 10, 10, 24, 24) { fill("#2563eb") }     // all of it in this colour
    icon(save, 40, 10, 24, 24)                         // in its own colours
}
```

An icon is an AeVG shape: `on_click`, `transform`, `opacity`, `bind_fill` and
the rest are as on any other. See `examples/vgicon_demo`.

### Pixels in a scene: `vg.image`

The other way round from `ui.svg`: a buffer of pixels a program computes,
drawn into an AeVG scene as an element. `image(x, y, w, h)` is an SVG
`<image>`-alike: its box is in viewBox units, and it is transformable,
hit-testable (`on_click`, `tooltip`), hideable (`visible_when`) and has
`opacity` like any shape. What it draws is set in its block, or later by
the node it returned, and the scene is presented again with
`scene_present` (or any flush: a click, a resize, the live loop).

```aether
buf = malloc(64 * 64 * 4)                 // RGBA8, straight alpha, row-major
img = image(10, 10, 80, 80) {
    image_pixels(buf, 64, 64)             // BORROWED: you own it, update it in place
    image_fit("contain")                  // stretch (default) / contain / cover / original
    image_rendering("pixelated")          // auto (smoothed, default) / pixelated
    on_click() callback |x, y| { ... }
}
image(0, 0, 100, 100) { image_bytes_str(png, png_len) }   // decoded by the toolkit, OWNED
... write into buf, then scene_present(node_scene(img))
image_set_pixels(img, other_buf, 128, 128)   // or a new buffer, or new dims
```

`image_pixels` borrows: the buffer must outlive the element, and every flush
re-reads it; the canvas copies it into the frame, so it may be freed or
resized the moment a flush returns. `image_bytes` / `image_bytes_str`
(PNG, JPEG, GIF, BMP: GdkTexture, ImageIO, GDI+, UIImage, BitmapFactory,
through `aether_ui_image_decode_rgba_impl`) decode into pixels the element
owns. The blit is each backend's scaled image draw: GTK4, AppKit, UIKit and
Android smooth a small buffer scaled up (bilinear), Win32 enlarges it
unsmoothed (nearest neighbour, on both its renderers: GDI+'s bilinear
blends a cell's centre at large scales, so the honest choice there is the
exact colour). `image_rendering("pixelated")` (CSS's `image-rendering`)
asks every backend for nearest-neighbour sampling, each source pixel a
crisp square, for that image; it is `canvas_image_smoothing(cid, 0)`, the
web canvas's `imageSmoothingEnabled`, around the one blit
(`examples/pixelated_demo`). A transform
moves, scales, turns, mirrors or slants the picture as it does any shape
(`examples/vgicon_demo`); a turned one is worked out once and kept until its
pixels or its place change. `examples/vg_image_demo` and `tests/vg_image_demo` are the
example and the pixel-reading spec; sae's `vg.raster` / `vg.image` sit on it.

`image_mask(rgba, w, h)` shows an image only where another picture has ink:
its alpha times the mask's, the mask stretched over the image's box whatever
the two sizes are. Borrowed, as `image_pixels` is; `image_mask_bytes(data,
len)` decodes one. Only the mask's alpha is read, not its colours.

### Frosted glass: `backdrop_blur`

```aether
rrect(40, 40, 220, 120, 18) {
    backdrop_blur(12)                       // the blur's standard deviation, in viewBox units
    fill("rgba(255,255,255,0.25)")          // the glass's tint; fill("none") for clear
    stroke("rgba(255,255,255,0.5)", 1)      // its edge
}
```

Inside the shape's outline, what was drawn before it on the same canvas is
blurred, and the shape's own paint goes on top: CSS's `backdrop-filter:
blur()`, for any rect, circle, path or image. It follows the shape's
transform, `opacity` fades it with the shape, and the shape's own `shadow` is
not seen through it. Two limits: a *widget* behind the canvas is not blurred,
and where the canvas was left see-through so is the glass, so paint a
background first. On Windows the plain GDI renderer
(`AETHER_UI_WIN32_RENDERER=legacy`) draws the shape without the blur. It is
worked out at every flush: about 1 ms for a window-sized pane in optimised
code, 10 ms at `-O0`, besides drawing what is behind it once more.
`examples/glass_demo` shows both.

## Reactive state

```aether
counter = ui.ui_state(0)              // create state cell
ui.text_bound(counter, "Val: ", "")   // auto-updating text
ui.ui_set(counter, 42)                // triggers re-render
val = ui.ui_get(counter)              // read current value
```

Observers of state (`computed_s`, `each_bind`) run on every set. To change
several cells as one, set them in a batch: observers then run once each, after
all of them, so a computed cell over two inputs never sees one new and one old.

```aether
ui.computed_s(|| {
    _r = ui.ui_set_s(full, string.concat(ui.ui_get_s(first), ui.ui_get_s(last)))
}, first, last)
ui.ui_batch() callback {
    _a = ui.ui_set_s(first, "Grace")
    _b = ui.ui_set_s(last, "Hopper")   // `full` recomputes once, here
}
```

An `each_bind` stops when its each group's container is destroyed.

Cells are typed (`ui_state_s`, `ui_state_i`, `ui_state_b`, `ui_state`), and a
widget binds to one once, so the code that changes it never touches a widget:

```aether
status = ui.ui_state_s("ready")
busy = ui.ui_state_b(0)
ui.bind_text(ui.text(""), status)        // the label follows `status`
ui.bind_enabled(save, busy, 1)           // greyed while `busy` is 1
ui.ui_set_s(status, "saving...")         // every bound widget follows
```

[docs/guide/state-and-binding.md](docs/guide/state-and-binding.md) has the
whole set (`bind_hidden`, `bind_value`, `textfield_bound`, derived state) and a
worked example.

## Background work

```aether
_ok = ui.background(|| {
    r = malloc(sizeof(Scan)) as *Scan     // on a pool thread: block freely
    scan_disk(r)
    return r as ptr
}) callback |result: ptr| {
    sc = result as *Scan                  // on the UI thread: touch widgets
    ui.set_text(status, "${sc.files} files")
    free(result)
}
```

`work` runs on one of Aether's `std.worker` pool threads; its `ptr` result is
handed to the completion **on the UI thread**, so the completion may set text,
rebuild lists and read state without a race. The backend installs the poster
(`g_idle_add`, a `PostMessage` to a message-only window, `dispatch_async` to the
main queue) that `std.worker` leaves to its host. `ui.on_ui_thread()` says
which thread the caller is on; `ui.background_detached(work)` drops the result.
Under `AETHER_UI_HEADLESS` there is no loop to post to on GTK4, Win32 and
AppKit, so completions wait on `worker.drain()`.

`background`'s completion runs whatever happened meanwhile, including after
the window that started the work has closed. When the result is for a widget,
own the work by it:

```aether
job = ui.background_for(panel, |job: int| {
    r = new_scan()
    while more_to_scan(r) {
        if ui.background_cancelled(job) == 1 { return r as ptr }   // stop early
        scan_some(r)
    }
    return r as ptr
}, |result: ptr| {
    show_scan(panel, result)      // panel is still alive
    free(result)
}, |result: ptr| {
    free(result)                  // panel was destroyed, or the job cancelled
})
ui.background_cancel(job)         // e.g. from a Stop button
```

When the work finishes, `done` runs only if `owner` (a widget handle; for a
window, its body) is still in the registry and the job was not cancelled;
otherwise `dropped` runs instead, so the result is still freed and nothing
touches a dead widget. Cancelling is cooperative: `work` polls
`background_cancelled(job)`.

## Timers and the frame clock

```aether
t = ui.timer(250) callback { refresh() }          // repeats until timer_cancel(t)
o = ui.timer_once(1500) callback { hide_toast() }  // runs once; timer_cancel(o) first stops it
f = ui.on_frame() callback |t_ms: float| {        // once per display frame
    angle = angle + spin * (t_ms - last_ms)
    last_ms = t_ms
    redraw()
}
ui.frame_cancel(f)
```

All three run on the UI thread. `timer_once` cancels its timer before it runs
the block, so a block slower than its own delay still runs once. (`after` is an
Aether keyword, hence the name.)

`on_frame` is the display-synced tick, requestAnimationFrame-shaped: GTK4's
frame clock (a tick callback on the main window), a `CADisplayLink` from the
screen on macOS 14+ (`CVDisplayLink` before) and on iOS, Android's
Choreographer, and `DwmFlush` on a helper thread on Windows, which has no vsync
callback. `t_ms` is milliseconds on a monotonic clock (the frame's vsync time
where the platform gives one), the same for every subscriber in one frame and
strictly increasing. The clock runs only while something is subscribed.

A display can stop delivering frames: a GTK window that is realized but never
mapped (`AETHER_UI_HEADLESS`), a display that sleeps, a backgrounded mobile
app, a Windows session with no compositor (SSH, services). After 100 ms without
a native frame a timer at the display's refresh rate stands in until native
frames resume, so `on_frame` throttles but never silently stops.
`ui.frame_source()` reports the effective clock of the last frame
(`gtk-frame-clock`, `cadisplaylink`, `cvdisplaylink`, `choreographer`,
`dwm-flush`, or `timer`), and `ui.frame_count()` the frames delivered so far.
[`examples/frametick_demo`](examples/frametick_demo) and its spec count frames
over half a second and check their timestamps against wall time.

### A clock a test advances

`timer`, `timer_once`, `on_frame` and a vg scene's animations read one clock.
It is the machine's monotonic clock unless the app is started with
`AETHER_UI_CLOCK=manual`, when it stands still until it is advanced:

```sh
AETHER_UI_CLOCK=manual AETHER_UI_TEST_PORT=9222 ./build/clock_demo &
curl -X POST 'http://127.0.0.1:9222/clock/advance?ms=250'   # {"ran":17,"now_ms":250.000}
curl 'http://127.0.0.1:9222/clock'                          # {"mode":"manual","now_ms":250.000,"pending":6}
```

Every timer that falls due in the time given, and a frame each 60th of a
second, has run when the call answers, in the order of their times, each
seeing the clock at its own time. A spec then asserts "three ticks, the third
at 300" and waits for nothing. `ui.clock_mode()` says which clock it is
(`"manual"` or `"real"`), `ui.clock_now_ms()` the time on it, and
`ui.clock_advance(ms)` moves it from inside the app. On the machine's clock an
advance is refused (409, or -1).

Not on this clock, so not held by it: the toolkits' own transitions (remove
those with `AETHER_UI_NO_ANIMATION`), the window in which a
`shortcut_chord`'s second key counts, and what a backend times for itself (a
tooltip's delay). [`examples/clock_demo`](examples/clock_demo) and its spec
run both ways.

### What held the UI thread

`ui.stall_watch(100)` (or `AETHER_UI_STALLS=100` in the environment, with the
driver) keeps a journal of the pieces of work that held the UI thread for 100
ms or more: the last 64, how long each took, when, and what it was where that
can be known.

```sh
curl 'http://127.0.0.1:9222/debug/stalls?over=100'
# {"watching":100,"recorded":3,"stalls":[
#   {"at_ms":412.0,"ms":300.2,"what":"driver POST /widget/5/click"},
#   {"at_ms":980.7,"ms":300.1,"what":"timer_once"},
#   {"at_ms":1502.3,"ms":281.9,"what":"ui thread"}]}
```

A `timer_once` block, a frame's `on_frame` blocks and a driver request are
timed exactly and named. Everything else (a person's click, a layout, a
draw) is seen from outside, as a 20 ms beat on the UI thread coming late, and
is `"ui thread"`: how long, not what. (Where the toolkit runs such work while
a driver request is still being answered, as AppKit does a timer's tick, it
is under that request.) A late beat is also what the system
holding the app back looks like (App Nap, a hidden window), so an unnamed
stall in an app nobody is looking at may be that. `ui.stall_count()` and
`ui.stalls_json(over_ms)` read it from inside the app.
[`examples/stall_demo`](examples/stall_demo).

## Widget accessors

A widget handle is a `ui.Widget` (`type Widget = distinct int`), not a plain
`int`: a field or local that holds one is typed `Widget`, "no widget" is
`NO_WIDGET`, and `w as int` unwraps one where it leaves the toolkit (an int
array, or an explicit parent: `text(row as int, "x")`). So a handle cannot land
where a number is wanted: `bg_color(nav, 0.2, 0.3, 0.4)` inside a block (the
ambient setter, meant as `style_bg_color(nav, …)`) is a compile error rather
than the wrong widget painted the wrong colour.

```aether
ui.set_text(handle, "new text")       // a label, a textfield or a textarea
text = ui.get_text(handle)            // a textfield or a textarea
ui.set_toggle(handle, 1)              // set toggle on/off
value = ui.get_toggle(handle)
ui.set_slider(handle, 75.0)           // set slider position
value = ui.get_slider(handle)
ui.set_progress(handle, 0.5)          // set progress bar
```

`set_text` writes a label, a textfield or a textarea, and `get_text` reads the
last two. A label reads back `""`: no platform exposes a getter for one, so
there is nothing honest to return.

A programmatic setter is **not** the user acting. None of these run the
widget's own `on_change`, so an app writing into its own fields does not fight
itself. `tab_select` is the deliberate exception and does notify, because a
tab change is a navigation the app usually wants to hear about.

### Sizing: a pin or a floor

```aether
ui.set_width(handle, 280)             // exactly this wide
ui.set_min_width(handle, 280)         // at least this wide
ui.set_height(handle, 120)
ui.set_min_height(handle, 120)
w = ui.get_width(handle)              // what it ACTUALLY got, 0 before layout
m = ui.get_min_width(handle)          // the floor as requested, 0 if none
```

`set_width` states a size and holds it. `set_min_width` states a size the
widget will not go below and stops there, so a parent that wants it bigger, or
a splitview divider dragged outward, still gets its way.

That difference is the whole point of having both. A side panel wants to open
at an inspector's width and still be draggable, and a pin cannot do the second
half: an exact size is not something a drag can move, so a panel was either
the right size or resizable. A floor gives both, and it is also what stops a
panel being dragged away to nothing.

The drag is real on every desktop backend, and the floor is honoured by each:
GTK4's paned and AppKit's split view stop at it, and win32's own divider drag
goes through the layout pass, whose clamp reads the floor.

`get_width` reads the allocation, so it answers 0 until the first layout pass,
and a widget tree with no window may never have one. `get_min_width` answers
what was requested, which is readable immediately. On GTK4 the two verbs share
one size request per axis, so a width given by `set_width` reads back through
`get_min_width` as well: what it reports is the size the widget will not go
below, which is true of either verb.

## Collections: lists, tables and trees

A `listbox` renders one row per item from a closure, and `table` and `tree` are
built on it, so all three share their selection behaviour.

```aether
lb = listbox(2) callback |item: ptr, i: int, row: Widget| {
    _lbl = text(row as int, (item as *Row).name)   // row: an explicit parent
}
listbox_update(lb, items)             // swap the model
on_select(lb) callback |i: int| { }   // a row was picked
i = listbox_selected(lb)              // which row, -1 for none
listbox_move(lb, from, to)            // reorder, in place
```

`listbox_multi` toggles rows instead, with `listbox_is_selected`,
`listbox_selected_count`, `listbox_set_selected` and `listbox_clear_selection`.

**Selection survives an update.** It is carried by ITEM, not by row index, so
refreshing, filtering, sorting or reordering keeps the row the user picked, and
it is dropped only when that item is gone. A table refreshing on a timer can
hold a selection.

### Tables

```aether
cols = table_cols()
table_col(cols, "Name", 160)
t = table(cols) callback |item: ptr, c: int| {
    return (item as *Row).name
}
table_update(t, items)
table_sorter(t, items)                // header clicks sort
table_filter_text(t, "needle")        // the search-box filter
item = table_item_at(t, table_selected(t))
```

Sorting orders the **view** and leaves the app's list alone, and a numeric
column sorts numerically, so 95 comes before 100 rather than after.

### Trees

```aether
root = tree_node("docs")
tree_add_child(root, tree_node("report"))
t = tree(roots)                       // roots is a std.list of nodes
tree_on_select(t) callback |node: ptr| { }   // the NODE, not a row index
node = tree_selected(t)
tree_set_expanded(root, 1)
tree_refresh(t)
```

The selection is a node, so expanding an unrelated branch keeps it, and
collapsing its parent then re-expanding brings it back rather than making the
user find their place again.

### Virtualized lists

`vlist` shows a window into a large model. Where the platform has a collection
view it uses it, otherwise it composes the window itself, and `vlist_native(v)`
says which. That matters to a test, because the two virtualize to different
numbers of realized rows.

## Commands, undo and keymaps

A `command` is one action with many surfaces: a button, a menu item and an
accelerator that all route through the same enable/disable state.

```aether
save = command("Save", "Ctrl+S", || { })
command_set_enabled(save, 0)          // greys every surface, key goes inert
command_attach(save, button)
```

Undo is an app-wide edit stack. `undoable` runs an action now and records how
to reverse it; `undo_group` collapses a gesture into one step, so a drag that
records an edit per pixel costs the user one undo press rather than thirty.

```aether
undoable("Add", || { attach_one() }, || { detach_one() })
undo_group("Move 3 frames") callback {
    nudge(a)
    nudge(b)
}
_u = undo()
_r = redo()
depth = undo_depth()
label = undo_label()
```

A **keymap** makes bindings data, which is what a "customise shortcuts" panel
needs. `shortcut` bakes its key into the registration and cannot be
enumerated or moved; a keymap separates the key from the command it names, so
either can change at runtime.

```aether
km = keymap(null)                            // or keymap(parent), chained
keymap_register(km, "file.save", save)       // a NAME is a command
keymap_bind(km, "Ctrl+S", "file.save")       // a KEY names a command
keymap_attach(km)                            // register the accelerators
_u = keymap_unbind(km, "Ctrl+S")             // the old key goes inert
keymap_bind(km, "Ctrl+Shift+S", "file.save") // rebound, at runtime
```

Keymaps chain, so an app keymap can ship defaults a user keymap overrides, and
`keymap_count` / `keymap_key_at` / `keymap_name_at` enumerate the bindings for
a rebind UI.

Once a keymap is attached it owns the keys of the commands registered in it: a
key bound after `keymap_attach` becomes a live accelerator at once, the
command's own `command(label, accel)` key stops firing on its own, and a
`menu_item_command` item shows the key the keymap binds **now**, relabelled
when a bind, unbind or register changes it.

### Key contexts, and keys in sequence

One key can mean different things in different places, and a binding can be
several keys one after another:

```aether
key_context(editor, "Editor mode=insert")        // what this panel is
key_context(sidebar, "Sidebar")

keymap_bind_when(km, "Ctrl+D", "editor.dup",  "Editor")
keymap_bind_when(km, "Ctrl+D", "tree.delete", "Sidebar && !renaming")
keymap_bind_when(km, "Escape", "editor.normal", "Editor && mode == insert")
keymap_bind_when(km, "Ctrl+K Ctrl+S", "file.save_all", "")     // everywhere
keymap_bind_when(km, "g g", "list.top", "Sidebar")
```

The contexts from the window down to the focused widget are a path
(`key_context_path()`: `gtk4 linux os=linux > Sidebar`), and a binding's
`when` is a predicate over it: words, `==`, `!=`, `!`, `&&`, `||`, brackets,
and `A > B` for a B somewhere inside an A. The window's own context names the
backend and the system, so one keymap can part on the platform.

Which binding, when several apply: the one whose predicate holds deepest in
the path (one with no predicate counts as deepest), then the nearest keymap
in the chain, then the one bound last. A binding to `""` is a stop: the key
does nothing there. A name with no command registered is passed over.

A sequence's first key is held (`keymap_pending`, `keymap_on_pending` for a
panel that shows what may follow). If the next key is not part of any
binding, or none comes within a second (`keymap_chord_ms`; `keymap_hold`
waits as long as it takes), the held keys are **replayed**: they run their
own binding if they have one (`Ctrl+K` bound alone beside `Ctrl+K Ctrl+S`),
and otherwise go to `window_on_key`'s handlers as the keys they were. So a
sequence can start with a key that is also bound alone, and a prefix is
never swallowed. Escape gives held keys up. A focused text field keeps the
keys that type, whatever is bound to them.

An app that takes its keys itself (a canvas drawing its own controls) says
where its focus is with `key_context_pin("Workspace > Canvas tool=pen")` and
gives its keys to `keymap_feed(km, key)`. `keymap_resolve(km, keys)` and
`keymap_keys_for(km, name)` answer "what would this run here" and "which keys
run this here". The wait is on ui's clock, so a test moves it
(`AETHER_UI_CLOCK=manual`). [`examples/keycontext_demo`](examples/keycontext_demo).

`shortcut_chord` is the older two-key form: timed inside each backend, with
no replay.

## Examples

To find the example that already does what you are writing, start from
[docs/guide/by-task.md](docs/guide/by-task.md).

| Example | Widgets demonstrated |
|---------|---------------------|
| [`examples/counter`](examples/counter) | text, button, hstack, vstack, spacer, divider, reactive state |
| [`examples/form`](examples/form) | textfield, securefield, toggle, slider, textarea, progressbar |
| [`examples/picker`](examples/picker) | picker (dropdown), picker_add, picker_set_selected, picker_get_selected |
| [`examples/styled`](examples/styled) | form, section, zstack, bg_color, bg_gradient, font_size, corner_radius |
| [`examples/system`](examples/system) | alert, clipboard, dark mode detection, sheet |
| [`examples/canvas`](examples/canvas) | canvas drawing, fill_rect, stroke, on_hover, on_double_click |
| [`examples/testable`](examples/testable) | AetherUIDriver test server, sealed widgets, remote control banner |
| [`examples/rebuild_demo`](examples/rebuild_demo) | clear_children / remove_child on a grid and a stack |
| [`examples/fileicon_demo`](examples/fileicon_demo) | file_icon, set_file_icon, the OS icon for a kind of file |
| [`examples/imagefill_demo`](examples/imagefill_demo) | image_fill: original / contain / cover / stretch |
| [`examples/keyhandler_demo`](examples/keyhandler_demo) | window_on_key type-ahead, and accelerator priority |
| [`examples/filedrop_demo`](examples/filedrop_demo) | on_file_drop, files dropped from another app |
| [`examples/svgimage_demo`](examples/svgimage_demo) | ui.svg: an SVG file as a widget, drawn through vg |
| [`examples/glass_demo`](examples/glass_demo) | Frosted glass (`backdrop_blur`) and a picture masked by a picture (`image_mask`) |
| [`examples/vg_image_demo`](examples/vg_image_demo) | vg.image: a program's RGBA buffer, a decoded PNG, fit modes, opacity and transform in a scene |
| [`examples/scrollbg_demo`](examples/scrollbg_demo) | small content inside a scroll area, and theming it |
| [`examples/dropon_demo`](examples/dropon_demo) | a grid's row dragged onto a target: `on_drag`, `widget_rect`, `widget_shown_rect` |
| [`examples/markdown_demo`](examples/markdown_demo) | ui.markdown: a Markdown document as a page to read, its links handed to the app |
| [`examples/scrollwide_demo`](examples/scrollwide_demo) | a row wider than the window in a scroll area: clipped, and no row decides the page's width |
| [`examples/pinsize_demo`](examples/pinsize_demo) | a stated width is the width given: text fields narrower than the platform's minimum, a canvas pinned below its creation size |
| [`examples/cssbatch_demo`](examples/cssbatch_demo) | 500 labels restyled from one handler: one load per sheet touched, not one per rule (GTK4, counted by `GET /style_loads`) |
| [`examples/barfill_demo`](examples/barfill_demo) | a pinned toolbar with a body that takes the slack |
| [`examples/frametick_demo`](examples/frametick_demo) | on_frame (the display-synced frame clock), frame_source, timer_once |
| [`examples/clock_demo`](examples/clock_demo) | `AETHER_UI_CLOCK=manual`: timers, frames and vg animations on a clock a test advances |
| [`examples/keycontext_demo`](examples/keycontext_demo) | `key_context`, `keymap_bind_when`: one key by where the focus is, keys in sequence held and replayed |
| [`examples/stall_demo`](examples/stall_demo) | `stall_watch`, `GET /debug/stalls`: what held the UI thread, and for how long |

## AetherUIDriver — automated UI testing, baked in

Aether UI ships with a built-in HTTP test server that lets any language
with an HTTP client drive the app:

```aether
ui.enable_test_server(9222)
```

Or set `AETHER_UI_TEST_PORT=9222` in the environment before launching —
no code changes needed. The server is linked only into a test build: build
with `AETHER_UI_WITH_DRIVER=1` set (`./build.sh` and aeb both honour it).
Without it the app links a no-op control surface and never opens a port, so
a release binary carries no listening socket. A red "Under Remote Control" banner is injected
so a user can't mistake a test-driven session for a real one.

The HTTP API exposes `/widgets` (list + filter), `/widget/{id}` (state),
`/widget/{id}/click | set_text | toggle | set_value` (mutations),
`/state/{id}` + `/state/{id}/set` (reactive-state cells), `/windows`
(`[{"id","title","live","mapped"}]`: `live` is that the window exists and is
not closed, `mapped` that the OS has it on screen, so a window that came up
differs from one `AETHER_UI_HEADLESS` only realized; `null` where a backend
cannot tell), and what a
headless app asked of the OS: `/opened_urls`, `/printed`, `/now_playing`, `/prompts`, and
`/prompts/answer?kind=&value=` to script a file dialog's answer. See the full
reference and end-to-end examples in
[`tests/test_driver.sh`](tests/test_driver.sh) (curl against every route)
and the Aether specs under [`tests/`](tests) driven by
[`tests/lib/uidriver.ae`](tests/lib/uidriver.ae). Set `AETHER_UI_HEADLESS=1`
to run any of them with no window on screen. On Linux a window that is not up
has nothing under the pointer and gets no real key: `AETHER_UI_HEADLESS=window`,
on a virtual screen (`xvfb-run`), puts it up and keeps the rest headless.

For most native UI frameworks you have to bolt on Selenium/Appium. With
Aether UI it's part of the framework and works identically on macOS,
Linux, FreeBSD, and Windows via the shared
[`backend/aether_ui_test_server.c`](backend/aether_ui_test_server.c).

### Widget sealing

Mark widgets as non-automatable — the test server returns 403 for sealed widgets:

```aether
danger = ui.btn("Delete Everything") callback { ... }
ui.seal_widget(danger)
```

This maps to Aether's `hide`/`seal` philosophy: the app author declares which
capabilities the test harness is denied, not the other way around.

## Architecture

| Layer | File | Role |
|-------|------|------|
| Aether DSL | `ui/module.ae` | Builder-pattern wrappers with `_ctx` auto-injection; surface verbs (`window`/`render_to`/`record`) |
| GTK4 backend | `backend/aether_ui_gtk4.c` | Linux + FreeBSD: GTK4 C API calls, Cairo canvas, test server |
| macOS backend | `backend/aether_ui_macos.m` | macOS: AppKit Objective-C |
| Win32 backend | `backend/aether_ui_win32.c` | Windows: USER32 + GDI+ + Common Controls |
| UIKit backend | `backend/aether_ui_uikit.m` | iOS / iPadOS: UIKit Objective-C, one `UIWindowScene` |
| C header | `backend/aether_ui_backend.h` | Shared backend ABI — implemented by all four backends (five platforms; FreeBSD shares GTK4) |
| Build script | `build.sh` | Auto-detects platform (Darwin/Linux/FreeBSD/MinGW) |
| Spec matrix | `tests/spec_matrix.sh` | Runs every AetherUIDriver spec, one app at a time |
| Widget tests | `tests/test_widgets.c` | Cross-platform C-level smoke suite (40 assertions) |
| Driver tests | `tests/test_driver.sh` | HTTP integration against the embedded test server |
| Benchmarks | `benchmarks/bench_widgets.c` | CSV microbenchmarks — widget create, layout, state, canvas |

## Platform support

| Platform | Backend                         | Status                                                                             |
|----------|---------------------------------|------------------------------------------------------------------------------------|
| Linux    | GTK4  (`backend/aether_ui_gtk4.c`)      | Full — all widgets, canvas, events, styling, AetherUIDriver test server            |
| macOS    | AppKit (`backend/aether_ui_macos.m`)    | Full — all widgets, canvas, events, styling, AetherUIDriver test server            |
| Windows  | Native Win32 (`backend/aether_ui_win32.c`) | Full — USER32 + GDI+ + Common Controls v6 (themed); the system UI font at the monitor's DPI (per-monitor DPI v2, re-fonted on a DPI change); follows the system's dark mode (title bar, ground, controls); AetherUIDriver via winsock2 |
| FreeBSD  | GTK4  (`backend/aether_ui_gtk4.c`)      | Full — shares the Linux backend; clang build, private-Xvfb spec runs           |
| iOS      | UIKit (`backend/aether_ui_uikit.m`)     | Whole ABI implemented; AetherUIDriver served on the main thread. CI links `listbox_demo` against `ae build --target=aarch64-ios-simulator --emit=staticlib`, installs it in a booted iPhone simulator and runs its driver spec there (ci.sh Phase 1e2). No menu bar, tray, or window resize (those routes answer 404); file pickers are async on iOS and answer an empty selection. |

"Full" above means the backend implements the whole widget/canvas/event/
styling surface plus AetherUIDriver — not that every suite is green on every
box. `tests/spec_matrix.sh` is the authority; run it on the platform you care
about. Most recent full runs: Linux 228/0, FreeBSD 223/0 (only `lismusic`,
which needs the sqlite contrib archive installed on that host).

## Status

All groups (1-7) plus AetherUIDriver are implemented on every backend.
`./build.sh tests/test_widgets.c test_widgets` builds the cross-platform smoke
suite (47 assertions, headless) and `./build.sh benchmarks/bench_widgets.c
bench_widgets` builds the microbenchmarks, which print a CSV of per-operation
latencies. `./ci.sh` runs everything.
