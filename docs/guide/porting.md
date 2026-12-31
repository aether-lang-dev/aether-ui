# Porting an app to aether-ui

For whoever (person or coding agent) is bringing an existing app to Aether
and aether-ui: a Qt/QML app, a web page, a SwiftUI or GTK program. It says
in what order to work, how to build and test, and where the DSL already has
the answer. It is written so that a model that is not a frontier one can
follow it start to finish; nothing here depends on the app.

Read [AGENTS.md](../../AGENTS.md)'s "Write app code like this" first. This
page assumes it.

## The order of work

1. **List what the user can do.** One row per behaviour (B1, B2, ...): what
   the user does, what happens, and where in the original's source it is.
   This list is the port's definition of done. Note too what the original
   does that should not be copied: its own window chrome, an empty
   function a button calls, plumbing with no counterpart (a global utility
   object, a thread class). Decide each one and write the decision in the
   port's README.
2. **Skeleton.** Toolchain pinned, the build script, the test runner, the
   fixture data, an empty `GAPS.md`, and a window whose regions match the
   original's with placeholder contents. Its spec finds each region.
3. **One behaviour at a time**, in the order the user meets them. Each is
   done when its spec passes, the code reads in the DSL's shape, and it is
   committed. Never two behaviours in one commit.
4. **The look**: the original's palette, striping, selection, dark mode.
   A driver screenshot beside the original's in the README.
5. **Platforms**: specs pass on macOS (AppKit) and Linux (GTK4); Windows at
   least builds and links. The README says what was run where.

## Rules that hold throughout

- **One Aether codebase**, in its own folder. The original stays as the
  reference, unchanged.
- **Licence**: keep the original's, put its author's copyright at the top of
  each ported file, and name the commit ported from.
- **No C or C++ of your own.** If Aether or aether-ui cannot do something,
  that is a gap (below), not a reason to write a shim.
- **No global mutable state.** The app's state lives in a struct (the open
  file, the current result, the selection, the work in flight) passed
  explicitly; state that widgets show is a state cell they are bound to
  ([state-and-binding.md](state-and-binding.md)).
- **Write in the DSL's shape** from the first line: nested blocks, each
  widget sized and styled in its own block, loops as `for`, strings as
  `"${...}"`. Check each commit against AGENTS.md's "Instead of / Write"
  table.
- **A gap goes in `GAPS.md`, not round it.** When the toolkit is missing
  something or does it wrong (a region that does not fill with `weight(1)`,
  a verb that does nothing in a block), add a row: what you needed, the
  smallest repro, what you did meanwhile. Do not patch the toolkit's
  checkout, and do not hide the gap under `on_layout` arithmetic. A small,
  honest workaround with a row in GAPS.md is right; a clever one without
  is wrong.
- **Tests are real** (below). "It compiles" and "it looked right" are not
  done.

## Toolchain and build

Install a pinned toolchain with aeb's `get.sh`, not from source:

```sh
curl -fsSL https://raw.githubusercontent.com/aether-lang-dev/aeb/main/get.sh \
  | AE_PIN=<release> AEB_REF=<aeb tag> sh
```

Write the same pins into the port (a `pins` file) and move them only when
a newer release is needed, saying why in the commit.

aether-ui comes from a sibling checkout, linked into the port with a
relative symlink (`port/aether-ui -> ../aether-ui`), not a submodule. If a
build says `Undefined function 'ui.window'`, the link points at nothing:
check it before anything else. Three ways to build an app:

- `aether-ui/build.sh path/to/app.ae app-name`: one file, quick; the binary
  lands under aether-ui's `build/`.
- An aeb `.build.ae` using `build_support.aetherui`'s `ui_backend` (as every
  `examples/*/.build.ae` does).
- The port's own `ae build app.ae --lib aether-ui`, from a Makefile or
  script: `import ui` brings the backend for the target, with no flags or
  file list of the port's own (README, "Using aether-ui from your own
  build"). Do not copy the per-OS file list out of `build.sh` or
  `ui/module.ae`, and don't pass the backend's sources as `--extra`: they
  would be linked twice.

**Whichever way, the driver is left out unless the build asks for it**:
`-DAETHER_UI_WITH_DRIVER` to `ae build`, `AETHER_UI_WITH_DRIVER=1` in the
environment for `build.sh` and aeb. So no release ships a listening socket. Built without
it the app runs, but never opens its test port, and every spec fails waiting
for it.

Wrap whichever you use in the port's own `build.sh`.

## Read before writing

The language, from the [Aether repository](https://github.com/aether-lang-dev/aether):

- `docs/closures-and-builder-dsl.md`: the builder DSL every aether-ui
  window is written in, and `callback |x| { ... }`.
- `docs/closures-and-lifetimes.md`: what a closure captures and for how
  long, for callbacks that outlive the function that made them.
- `std/worker/README.md`: `worker.run(work, done)` runs `work` on a pool
  thread and `done` on the UI thread. It replaces a worker thread class,
  signals and queued connections.
- `examples/08-rosetta/`: small tasks in idiomatic Aether.

aether-ui, in this order:

- [AGENTS.md](../../AGENTS.md): "Write app code like this", then "Idioms
  that keep biting" and "Platform traps".
- `examples/calculator/calculator.ae`: a whole window in 90 lines.
- [dsl-with-scope.md](dsl-with-scope.md): its table of in-block words
  (`weight`, `width`, `height`, ...) and their handle forms.
- [state-and-binding.md](state-and-binding.md): a status line and a button
  greyed while work runs.
- [by-task.md](by-task.md): for each piece you are about to build, the
  example (with its spec) that already does it. Open it and copy its shape.

## Laying out

Most layouts are three words, inside the blocks:

| For | Write |
|---|---|
| A region that takes the leftover space | `weight(1)` in its block |
| A fixed-width column, a fixed-height bar | `width(400)`, `height(150)` in its block |
| A sidebar the user can drag, opening at 200 | `sp = splitview("h") { … }`, then `split_set_position(sp, 200)`; `min_width(200)` in the pane's block for a floor |
| A grid of results that fills its region | `datagrid(0, 0, 0, 0, 0) { cells() callback …; headers() callback … }` |
| A new result of any size in that grid | `datagrid_set_rows(g, n)`, `datagrid_set_cols(g, n)` |

These hold on every backend: a region filled with `weight(1)` is filled at
the window's first size, and follows it as it grows and as it shrinks. If
one does not, it is a gap. Prove it with numbers (below), then file it.

## Testing

AetherUIDriver is WebDriver for aether-ui apps, built into the app itself:
a spec drives the real, running app over HTTP, finds widgets, clicks and
types into them, and reads their state back.

**Running the app under test**

- Build it with the driver (see "Toolchain and build"), and start it with
  `AETHER_UI_TEST_PORT=<port>` in its environment. An app arms the driver
  with `if os_getenv("AETHER_UI_TEST_PORT") != null { enable_test_server(9222) }`
  in its window block; the variable's port wins over the 9222.
- macOS and Windows: add `AETHER_UI_HEADLESS=1`. The window is laid out but
  never shown, and modal dialogs are answered by the driver instead.
- Linux (GTK): run under Xvfb with `AETHER_UI_HEADLESS=window`
  (`AETHER_UI_HEADLESS=window xvfb-run -a -s "-screen 0 1600x1000x24" ./app`).
  With `=1` the window is never presented on GTK, so points picked in it
  (`/window/pick`) and real input find nothing. `=window` puts it up, and
  dialogs, links and the clipboard are still the driver's. macOS and Windows
  take `=window` as `=1`, so one runner script can say it everywhere.
- One runner script (`tests/run.sh`) builds the app, starts it on a free
  port, waits for its "AetherUIDriver: listening" line, runs every spec,
  and stops the app by its PID. A spec that leaves the app running failed.

**What a spec checks**

- Write specs in Aether with `std.spec` and `tests/lib/uidriver.ae`. Copy
  the shape of `tests/datagrid_demo/spec_datagrid_demo.ae`;
  `tests/test_driver.sh` shows every route with curl. Try the routes by hand
  once before writing a spec.
- Check what the user would see, read back from the app: a cell's text, a
  label, the window title, the clipboard (`uidriver.clipboard()`). Never
  the app's own variables.
- Dialogs: `GET /prompts` lists the dialogs the app asked for;
  `uidriver.answer_prompt(kind, value)` queues the answer before the click
  that opens one, so "Open file" is tested with a real path.
- Layout as numbers, not by eye: read `x`, `y`, `w`, `h` with
  `uidriver.widget_int_field_by_id(id, "h")` and assert that the regions
  fill the window, at its opening size and after `uidriver.resize_window`
  both larger and smaller. `tests/gridfill_demo` is a spec of exactly that.
- Give widgets findable texts, so specs do not depend on widget order.
- Test against fixture data a script makes (a small database, a folder of
  files), never against anything already on the machine. Include the edge
  cases: an empty value, a very long one, a very large set.
- Before trusting a spec, break the code it checks once and watch it fail.

## Done

- Every behaviour on the list has a passing spec, and the runner runs them
  all.
- The README says what the port is, the original's commit and licence, how
  to build and test it, each decision made about the original's quirks, and
  what was run on which platform.
- `GAPS.md` lists every gap met, each with its repro, or says there were
  none.
- The original is unchanged.
