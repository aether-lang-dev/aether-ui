# Notes to self (LLM assisting on Aether UI)

Not a CLAUDE.md — short, opinionated, written for a future LLM picking up mid-task. Re-read at start of every session.

## Context
This file covers UI/UX development for the Aether UI component. For language-level questions, the compiler, standard library, or general Aether idioms, consult the primary [Aether LLM.md](https://github.com/aether-lang-org/aether/blob/main/LLM.md).

## What Aether UI is
A declarative widget DSL for Aether, porting the Perry UI framework. It supports Linux (GTK4), macOS (AppKit), and Windows (native Win32), sharing a common backend ABI in `aether_ui_backend.h`.

## Development Principles
- **Config IS Code**: Aether UI follows the trailing-block builder pattern. Don't add config loaders; use the DSL.
- **Cross-Platform ABI**: Any new widget functionality must be implemented in all three backends (GTK4, AppKit, Win32). Use the `aether_ui_backend.h` ABI as the single source of truth.
- **Compile the Win32 backend before claiming it works**: nothing in CI RUNS Windows, so `aether_ui_win32.c` is the one file that can be edited and shipped without ever being compiled, and has been. `ci.sh` cross-compiles it (and the shared driver and system-extras sources) whenever a mingw-w64 compiler is on the box, and the CI workflow has an isolated `win32-crosscheck` job that does the same. It LINKS as well as compiles, because a Windows API whose import library is missing compiles fine and fails at link. Locally: `brew install mingw-w64` then `./ci.sh`.
- **Headless Testing**: All UI operations that would normally show a modal (alerts, file pickers) MUST honor the `AETHER_UI_HEADLESS` environment variable by returning early on CI to prevent hanging the test runner.
- **AetherUIDriver**: The built-in HTTP test server is the primary way to test UI interactions. It must be maintained to expose widget state and mutations consistently across platforms.
- **Report the EFFECTIVE state, never the requested one**: when a backend cannot do exactly what was asked, it applies the closest honest thing and its getter says which. A Win32 `STATIC` has no head ellipsis, so `text_truncate(h, "head")` applies tail and reports `tail`; contain and cover on an image apply as original there and report `original`; a `"blur"` scrim material degrades to `"tint"` and `overlay_material_effective` says so. A getter that echoes the request back cannot distinguish "applied" from "silently ignored", which makes any spec built on it green against the bug.
- **State cross-platform defaults explicitly**: two toolkits will each have their own, and an unset default silently means different behaviour per backend. `GtkPicture` defaults to CONTAIN while `NSImageView` defaults to ProportionallyDown, so an image with no `image_fill` call behaved differently on Linux and macOS until both were set at creation.

## Write app code like this (read before writing any)

aether-ui's surface is a builder DSL: each thing is declared where it lives
and configured inside its own block. Code that reads like C with closures
(handles declared up front and styled after, a label `set_text` in ten
places, layout fixed up in `on_layout`) works, but it is the wrong shape.
Before writing UI code, read:

- `examples/calculator/calculator.ae`, the shape in 90 lines;
- [docs/guide/dsl-with-scope.md](docs/guide/dsl-with-scope.md), above all
  its table of in-block words and their handle forms;
- [docs/guide/state-and-binding.md](docs/guide/state-and-binding.md) for
  anything shown in more than one place or changed from more than one place;
- [docs/guide/by-task.md](docs/guide/by-task.md): the example that already
  does what you are about to write;
- [docs/guide/porting.md](docs/guide/porting.md) when the job is a whole
  app: the order of work, building with the driver, and testing.

Then check the code against this list:

| Instead of | Write |
|---|---|
| `nav = NO_WIDGET` … `style_width(nav, 72)` after its block | `vstack(4) { width(72); … }`: size and style inside the block |
| `_sp = spacer()`, `_title = text("x")` | `spacer()`, `text("x")`: name only what is used later |
| `set_text(status, …)` in every task | `status = ui_state_s("")`, `bind_text(text(""), status)` once, then `ui_set_s(status, …)` |
| `style_enabled(btn, 0)` … `style_enabled(btn, 1)` around work | `bind_enabled(btn, busy, 1)` on a `ui_state_b` |
| `g.datagrid_cells() callback …` after creating the grid | `datagrid(…) { cells() callback …; headers() callback … }` |
| `on_layout(x) { height(y, h - 174) }` to make something fill | `weight(1)`; if weight does not fill, it is an aether-ui bug: write a repro and fix it in the backend |
| `datagrid(1000000, 32, 20, 5, 0)`, columns hidden, `datagrid_set_height` to fill a region | `datagrid(0, 0, 0, 0, 0) { … }`: 0 shown rows and columns fill the region, whatever its size |
| `g.rows = n` (or a grid made huge up front) | `datagrid_set_rows(g, n)`, `datagrid_set_cols(g, n)` for each new result |
| `string.concat(string.concat("n: ", string.from_int(n)), " rows")` | `"n: ${n} rows"` |
| `i = 0` / `while i < n { … i = i + 1 }` | `for (i = 0; i < n; i++) { … }` |
| `x = 0 - 1` | `x = -1` |

## Branching: there isn't any
Nic and Paul commit and push **direct to `main`**. No feature branches, no PRs.
If you are an assistant here: put the commit on `main` and push it — do NOT
helpfully create a topic branch "to be safe", that just strands work somewhere
nobody looks. What replaces branch review is `./ci.sh` green BEFORE the push.
(Same rule in the aeb repo.)

## Building / Testing
- **Compiler**: Uses system-wide `aetherc` (v0.140.0+).
- **Environment**: Headers are in `/usr/local/include/aether/`, libraries in `/usr/local/lib/aether/`.
- **Build**: `./build.sh <source.ae> [output]`
- **CI**: `./ci.sh` runs the full lifecycle: build, smoke test, and HTTP driver integration tests.
- **Bootstrap**: If Aether is missing from `/usr/local/`, use `./bootstrap_aether.sh` to fetch and build it locally.

## Files/dirs worth knowing
- `deps/ae2d`: **a git submodule** (`git submodule update --init`), two layers:
  `ae2d/`, the 2D kernel (scenes as records, the CPU rasteriser, the GPU
  consumer), and `vg/`, AeVG's drawing language over it. They are a package of
  their own (`aether-lang-dev/ae2d`) so that Ae3D can use them without this
  toolkit and this toolkit never depends on Ae3D. Change them THERE, push, then
  move the submodule here. Every compile that reaches vg needs its root on the
  module path: `--lib <aether-ui> --lib <aether-ui>/deps/ae2d` (`build.sh`,
  `ci.sh` and `aether.toml`'s `[patch]` do it; a downstream project names it
  itself, since a dependency's manifest does not reach its consumer).
- `vg/`: the part of AeVG that needs a window: `vg.live`, `vg.backend.canvas`,
  `vg.chart`. It and `deps/ae2d/vg` are one package on the module path, so a
  module's name is in one of them only. What vg asks of its host is
  `vg_host_*`, answered in `backend/aether_ui_system_extras.c`.
- `ui/module.ae`: The Aether-facing surface (imports, DSL wrappers).
- `backend/aether_ui_backend.h`: The backend ABI.
- `backend/aether_ui_<platform>.c/m`: The native platform implementations.
- `backend/aether_ui_test_server.c/h`: The shared HTTP test server — used by
  **every backend**. GTK4's own embedded server is gone
  (docs/design/one-driver-not-two.md); a route or a `/widgets` field goes in
  this one file and every platform has it. (`widget_to_json` in
  `aether_ui_gtk4.c` is what is left of the old server: it has no callers.)
- `ci.sh`: The canonical source of truth for the CI test pipeline.
- `tests/spec_matrix.sh`: Runs every Aeocha suite and tabulates. The platform
  parity baseline in one command — `./tests/spec_matrix.sh [suite...]`.
  Needs `aeb .all.ae` first. macOS is 98/98 green as of 2026-07-17.
- `examples/`: The source of all example apps.
- **Building**: the real build path is `aeb` (`aeb .all.ae`, per-app
  `.build.ae` nodes, backend link block in `build_support/aetherui/module.ae`).
  A plain `ae build` (RexxAE's Draw) gets the backend from `import ui`:
  `ui/module.ae`'s per-`target.platform` block of @source, @link, @cflags and
  @pkg_config (Aether >= 0.1007.0). aeb compiles those @source and @link lines
  but not @cflags/@pkg_config, which `build_support/aetherui/module.ae` still
  adds. `./build.sh <src.ae>` drives aetherc and the C compiler itself and
  takes the lists from `tools/ui-flags`. If you change how a backend links,
  change ALL THREE: `ui/module.ae`, `tools/ui-flags` and
  `build_support/aetherui/module.ae`. `ci.sh` Phase 1c2a builds and runs an
  app with `import ui` alone. The driver is one C macro, AETHER_UI_WITH_DRIVER,
  read by `backend/aether_ui_control.c`.

## Idioms that keep biting
- **Widget Registry**: Native widgets (GtkWidget*, NSView*) are registered in a flat global array and referenced via 1-based integers (`handle`). Never leak these handles.
- **Handles are `Widget`, "no widget" is `NO_WIDGET`.** `type Widget = distinct int`: builders return one, handle-form verbs take one, struct fields and locals holding one are typed `Widget` (`status = NO_WIDGET`, not `= 0`, or the later `status = text(...)` is a re-bind error). Unwrap with `w as int` only where a handle leaves the toolkit's types: an int array, a C call of the app's own, or an explicit parent (`text(row as int, "x")`, the builder's `_ctx: ptr` slot). Canvas, gpu and native-view ids, state handles, windows, overlays, sheets, menus, timers and trays stay `int`. A handle where a number is wanted is now E0200: `ci.sh` Phase 0c keeps `bg_color(nav, r, g, b)` refused.
- **Sealing**: Use `ui.seal_widget()` and `ui.seal_subtree()` to protect widgets from automation in test environments.
- **Imports**: All examples must use `import ui`.
- **Apps call the `ui` module, never the backend ABI.** An example or app reaches aether-ui through `ui` (and `vg`): `ui.set_text`, `ui.style_*`, the builders. It never declares `extern aether_ui_...` itself: those are the backends' C functions, for `ui/module.ae` to call, and the module often does more than the bare call (`set_text` covers labels, which the bare text setter skips on GTK4). If a function an app needs is missing, add a thin one to the module. `ci.sh` Phase 0b fails on such an extern.
- **CSS**: In the GTK4 backend, avoid global CSS. Apply styling using `aether_ui_apply_css` which scopes rules to a specific widget via a handle-derived class name (`.aui-{handle}`).
- **CSS is a back-channel, not just styling.** `ui.transition()` and
  `ui.style_opacity()` both travel to the backend as CSS declarations
  (`transition: opacity 1200ms ease-out;` / `opacity: 0.15;`), because GTK's
  stylesheet *is* its animation engine. A non-GTK backend that treats
  `apply_css` as a pure no-op silently drops every declared transition. macOS
  parses those two declarations; win32 still drops them.
- **The DSL assembles TOP-DOWN.** A container is added to its parent *before*
  its own children arrive. Any backend logic of the form "decide something
  about this container based on what's inside it" must therefore be
  retroactive — at attach time the container is still empty. (This is what
  made canvas expansion, and Grand Perspective's treemap height, so subtle.)

## Platform traps that cost real time
- **macOS `char` returns.** libaether declares `string_char_at` as `char` but
  codegen prototypes it `int`. Only `AL` is defined for a char return on
  x86-64 — gcc zero-extends, Apple clang sign-extends. Any binary byte ≥128
  read through it comes back negative on macOS. Mask it (`if b < 0 { b += 256 }`).
- **Apple clang errors on `-Wint-conversion`** where gcc warns. Reusing one
  variable for two types compiles on Linux and fails the build on macOS.
- **macOS's allocator is a heap-corruption detector.** glibc rounds small
  mallocs up into bigger bins and quietly absorbs small overflows; macOS
  aborts. An abort on the Mac that "can't happen" is usually a real overflow
  Linux was hiding — reach for `-fsanitize=address` first, it names it instantly.
- **`gcc` on macOS is a clang shim, and `/bin/sh` under `make` does NOT see
  your PATH's GNU coreutils.** A `date +%s%N` that works in your shell can
  still emit a literal `N` inside a Makefile recipe.
