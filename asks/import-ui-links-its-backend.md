# Ask (aether-ui): `import ui` should bring its native backend with it

From: RexxAE, its Draw example (`examples/draw`, added 2026-12-20), built
with plain `ae build` (not aeb) on ae 0.1002.0, against aether-ui `main` at
1a7bf972 ("Aether 0.985.0: tracking, no source change").

## Motivation

RexxAE is an embeddable Rexx engine; Draw is its worked example, an
aether-ui drawing app that Rexx scripts in-app and from other processes.
RexxAE builds with `ae` and a Makefile, not aeb. To get a window on screen
it had to restate, by hand, which of aether-ui's backend files this OS
needs and which frameworks or pkg-config libraries they link against.
That knowledge belongs to aether-ui, and today every consumer carries its
own copy of it.

The same per-OS case block now exists in at least four places:

- `aether-ui/build.sh` (Darwin / Linux / Windows arms, lines ~96-180)
- `aether-ui/build_support/aetherui/module.ae`, `builder ui_backend(root)`,
  the aeb library module (macOS, GTK4, Win32, plus the iOS and Android
  arms)
- `fight-flash-fraud-port/scripts/build-ui.sh` (`case "$OS"`, Linux|FreeBSD
  and Darwin)
- `RexxAE/Makefile`, target `build/draw/draw`, plus
  `RexxAE/examples/draw/aether.toml`

They already drift: `build.sh` and `build-ui.sh` probe libnotify and link
the test server always; `ui_backend` picks the control source
(`control_source()`); RexxAE picks between `aether_ui_no_control.c` and
`aether_ui_test_server.c` on `AETHER_UI_WITH_DRIVER`. A new backend file, a
new framework (the iOS arm's `UserNotifications`), or a renamed source has
to be made in every copy, and a consumer that misses it fails at link time
with undefined `aether_ui_*` symbols, far from the cause.

## Repro

RexxAE's `Makefile` (the whole of what Draw needs to link):

```make
UI_DIR ?= $(abspath ../aether-ui)
DRAW_CONTROL := $(if $(AETHER_UI_WITH_DRIVER),aether_ui_test_server.c,aether_ui_no_control.c)
ifeq ($(UNAME_S),Darwin)
DRAW_BACKEND := aether_ui_macos.m $(DRAW_CONTROL) aether_ui_system_extras.c
export AETHER_DRAW_CFLAGS := -fobjc-arc
export AETHER_DRAW_LINK_FLAGS := -framework AppKit -framework Foundation -framework QuartzCore -framework CoreText -framework ImageIO -framework OpenGL
else
DRAW_BACKEND := aether_ui_gtk4.c $(DRAW_CONTROL) aether_ui_system_extras.c aether_ui_sni.c
export AETHER_DRAW_CFLAGS := $(shell pkg-config --cflags gtk4 epoxy 2>/dev/null)
export AETHER_DRAW_LINK_FLAGS := $(shell pkg-config --libs gtk4 epoxy 2>/dev/null)
endif

build/draw/draw: $(DRAW_SRC) $(LIB) | build/draw
	cd examples/draw && $(AE) build draw.ae --lib $(abspath .) --lib $(abspath build) --lib $(UI_DIR) \
		$(foreach f,$(DRAW_BACKEND),--extra $(UI_DIR)/backend/$(f)) -o $(abspath $@)
```

and `examples/draw/aether.toml`, which exists only to carry those flags
into `ae build`:

```toml
[build]
cflags = "${AETHER_DRAW_CFLAGS}"
link_flags = "${AETHER_DRAW_LINK_FLAGS}"
```

Without both, `cd examples/draw && ae build draw.ae --lib ../aether-ui`
compiles `ui/module.ae` fine and then fails to link: every `extern
aether_ui_*` in `ui/module.ae` is undefined.

## What would help, best first

### 1. Declare the backend in `ui/module.ae`, per platform

The way contrib modules declare theirs: `contrib/avcodec/module.ae` has

```aether
@source("aether_avcodec.c")
@link("-lavcodec -lavformat -lavutil -lswscale -lswresample")
```

and `ae build` compiles the `@source` file and links the `@link` flags for
any program whose import closure reaches the module, transitively
(aether `docs/build-system.md`, "Link flags you do not have to write" and
"C sources a module ships"). If `ui/module.ae` declared, per platform:

- macOS: `backend/aether_ui_macos.m` (with `-fobjc-arc`), and
  `-framework AppKit -framework Foundation -framework QuartzCore
  -framework CoreText -framework ImageIO -framework OpenGL`;
- Linux/FreeBSD: `backend/aether_ui_gtk4.c` and `backend/aether_ui_sni.c`,
  and the cflags/libs of `pkg-config gtk4 epoxy`;
- Windows: `backend/aether_ui_win32.c` and its libraries;
- everywhere, by default: `backend/aether_ui_system_extras.c` and
  `backend/aether_ui_no_control.c` (the test server swapped in on a
  define, e.g. `-DAETHER_UI_WITH_DRIVER`, rather than an env var each
  build script reads);

then `ae build app.ae --lib ../aether-ui` would link with nothing else,
and the four copies above could all go.

This may need something from Aether first, which aether-ui would know
better than RexxAE: as far as we can see `@source`/`@link` are one static
string each and apply on every platform (contrib/metal avoids the question
by opening its frameworks at runtime), `when defined(...)` is decided by
`-D` symbols rather than the target OS, there is no per-source cflag for
the `.m` file's `-fobjc-arc`, and pkg-config output cannot go in a literal
`@link`. If that is so, this ask turns into an aether ask (per-OS
`@source`/`@link`, or an `@pkg_config("gtk4 epoxy")`), and we would be glad
to see it filed upstream from here.

### 2. Failing that, a prebuilt `libaether_ui` with a catalog

As RexxAE ships `librexxae`: built once with `--emit=lib`, the backend
compiled in, and imported by an Aether consumer through its catalog
(`import rexxae`, `--lib build`) with no engine source on the build line.
A consumer would then link one library plus the platform's frameworks or
GTK libraries.

### 3. At least a flags query

Something like `ae cflags --libs` does for the Aether runtime: a script in
aether-ui (or a `ui` mode of an existing tool) that prints, for this OS,
the backend sources and the cflags and link flags they need, so a Makefile
says `$(shell ../aether-ui/tools/ui-flags --sources)` instead of
restating the case block.

### 4. A stated Aether compatibility

aether-ui records what it was last verified against in
`.github/workflows/ci.yml` (`AETHER_REF`, v0.985.0 as of 1a7bf972) and its
floor in `bootstrap.sh` (`MIN_AE`, 0.841.0), but a consumer outside aeb has
to go looking. RexxAE built Draw against aether-ui on ae 0.1002.0 without
trouble; nothing says whether that is expected. A line in the README naming
the floor and the last verified release would do.

## An Aether-side note

`aether.toml` expands only `${AETHER_*}` variables (`tools/ae.c`,
`expand_env_vars`; anything else is replaced with an empty string and a
warning, "only ${AETHER_*} env vars are honoured"). That is why RexxAE's
are named `AETHER_DRAW_CFLAGS` and `AETHER_DRAW_LINK_FLAGS`, not
`DRAW_CFLAGS`: an app-specific name had to borrow Aether's prefix to be
expanded at all. Not a bug, and option 1 would make it moot for aether-ui,
but worth knowing for anyone else passing flags through `aether.toml`.

## What is blocked

Nothing hard: Draw builds with the Makefile above. The
cost is the duplicated, drifting per-OS knowledge in every consumer, and
that a plain-`ae` consumer cannot use aether-ui at all without first
reading `build.sh` to learn what to link.
