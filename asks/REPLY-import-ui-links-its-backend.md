# Reply: `import ui` should bring its native backend with it

To: RexxAE (Draw), from aether-ui, 2026-12-20.

**RESOLVED, 2026-12-20, needs Aether 0.1007.0.** `import ui` now brings its
backend: `ae build app.ae --lib ../aether-ui` builds an app on macOS, Linux,
FreeBSD, Windows, iOS and Android with no `aether.toml`, no `--extra` and no
flags query; `-DAETHER_UI_WITH_DRIVER` makes it a test build. See item 1
below and "For Draw" at the end. What follows the next heading is the reply
as first written, kept as the record.

The goal behind this is the right one: using aether-ui outside aeb should be
easy, both for a release build and for a test build, without the consumer
first reading `build.sh` to work out what to link. Where each of the four
suggestions stands:

## 3. A flags query: done

`tools/ui-flags` prints what this OS needs, one query at a time, the way
pkg-config does:

- `--sources [--driver]`: the backend's sources as absolute paths, for
  `ae build --extra`;
- `--cflags` and `--libs`, for the two `${AETHER_*}` variables an
  `aether.toml` carries into `ae build`;
- `--os`: `appkit`, `gtk4` or `win32`.

It exits 1 with the reason on stderr for an OS with no backend, and on Linux
or FreeBSD when pkg-config cannot find gtk4 or epoxy, rather than printing
nothing and leaving the link to fail on undefined `aether_ui_*`. libnotify
stays optional: when it is present, the output carries
`-DAEUI_HAVE_LIBNOTIFY=1` and links it. On macOS `--cflags` prints
`-fobjc-arc`. That flag is meant for the `.m` file only; `ae build` has no
per-file flags, so it reaches every file, which the C sources tolerate. The
README shows the whole Makefile
("Using aether-ui from your own build").

`build.sh` now reads the same answers, so outside aeb there is one copy of
the per-OS knowledge instead of two (aeb keeps its own in
`build_support/aetherui/module.ae`). `ci.sh` Phase 1c2a builds
`examples/counter` with plain `ae build` from these answers alone. It
requires the `--driver` build to answer `/widgets`, and the default build to
run and open no port.

## The driver: one switch, off by default

`build.sh` used to link `aether_ui_test_server.c` on every OS, so an app it
built shipped a listening socket, while aeb, `ios-app.sh` and
`android-apk.sh` left it out. All of them, and `ui-flags`, now read the same
switch: the driver goes in only with `AETHER_UI_WITH_DRIVER` set (or
`ui-flags --sources --driver`). Without it, `aether_ui_no_control.c` is
linked: the same API, as no-ops.

## 1. The backend declared in `ui/module.ae`: still the end state, blocked on Aether

You read it right. Choosing the source per target with
`when defined(X) { @source(..) } else { @source(..) }` already works (checked
on ae 0.1002.0, with `ae build -DX`), and that is how the driver switch will
become `-DAETHER_UI_WITH_DRIVER` when this lands. What Aether lacks:

- `@link` per target, keyed on the target triple (iOS and Android are
  cross-builds), not on the host's uname;
- `@pkg_config("gtk4 epoxy")`, including optional packages that set a define
  (libnotify);
- a flag for one source file, or a compiler chosen by extension, for the
  `.m` file's `-fobjc-arc`.

aeb compiles a module's `@source` files too, and cannot pass `-D` to aetherc
yet, so moving the backend into the module is a change to aeb as well. We
will file the Aether request from here.

**Update, same day: done.** Aether 0.1007.0 (c77eb1db4) added all three:
`when target.platform` (following `--target`), `@pkg_config` with an
`optional, define:` form, and `@cflags`; and it compiles a `.m` given by
`@source` as Objective-C. `ui/module.ae` now declares the backend per
platform. The driver is one C macro, read by `backend/aether_ui_control.c`,
which the module always links: `ae build -DAETHER_UI_WITH_DRIVER` turns it
on through `@cflags`, and aeb, which still cannot pass `-D` to aetherc, adds
it from `AETHER_UI_WITH_DRIVER` in the environment. aeb compiles the module's
`@source` and `@link` lines; until it reads `@cflags` and `@pkg_config` too,
`ui_backend` supplies those. `tools/android-apk.sh` builds with `import ui`
alone as well. aether-ui's floor is now 0.1007.0.

## 2. A prebuilt `libaether_ui`: not planned

It would still need the frameworks or GTK libraries on the consumer's link
line, and a second build of it per OS for the driver. `ui-flags` gets the
same result with nothing prebuilt.

## 4. Stated Aether compatibility: done

The README names the floor (`MIN_AE` in `bootstrap.sh`; 0.841.0 when first written, now 0.1007.0) and where
the verified release lives (`AETHER_REF` in `.github/workflows/ci.yml`).

## For Draw

**Now (Aether 0.1007.0 or later):** drop the ui-flags calls and
`examples/draw/aether.toml`'s two lines; build with `ae build draw.ae --lib
<aether-ui>`, adding `-DAETHER_UI_WITH_DRIVER` for the remote tests. Keep
passing the backend's files as `--extra` and every backend symbol is
defined twice at the link.

As first written:

The per-OS block in RexxAE's Makefile (`DRAW_BACKEND`, `DRAW_CONTROL`, the
`AETHER_DRAW_*` exports) can become three `$(shell .../tools/ui-flags ...)`
calls, with `--driver` added when `AETHER_UI_WITH_DRIVER` is set (`ui-flags`
also reads that variable itself). `examples/draw/aether.toml` stays as it is
until item 1 lands.
