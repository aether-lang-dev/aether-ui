#!/usr/bin/env bash
# Build an Aether UI application.
# Usage: ./build.sh <source.ae> [output_binary]

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
AETHERC="aetherc"

# Aether headers/libraries. Prefer what `ae cflags` reports (works for both an
# installed prefix AND a dev build tree — e.g. the MSYS2/MinGW winbaz box, where
# aether lives at C:\Users\paul\aether\build with no /usr/local prefix). Fall
# back to the canonical Linux install layout when `ae cflags` is unavailable.
# The -f flags are how the generated C must be compiled: signed arithmetic that
# wraps, and from Aether 0.1025.0 -fno-ipa-bit-cp, without which GCC 15 and 16
# pass a wrong constant to a function at -O2 (Windows builds here are). They
# depend on the compiler, so it is named when it is not ae's own choice.
AETHER_FOR_CC=()
if [ -n "${CC:-}" ]; then AETHER_FOR_CC=(--cc "$CC")
elif [ "$(uname -s)" = "FreeBSD" ]; then AETHER_FOR_CC=(--cc clang); fi
# The include flags: -I and, since Aether 0.801.0, `-idirafter DIR` pairs (ae
# cflags moved the runtime/std header dirs there, so an -I-only filter drops
# aether_panic.h and friends).
AETHER_CFLAGS_INC="$(ae cflags ${AETHER_FOR_CC[@]+"${AETHER_FOR_CC[@]}"} 2>/dev/null | tr ' ' '\n' | awk 'p{print;p=0;next} /^-idirafter$/{print;p=1;next} /^-I/{print} /^-f/{print}' | tr '\n' ' ' || true)"
if [ -n "$AETHER_CFLAGS_INC" ]; then
    AETHER_INCLUDES="$AETHER_CFLAGS_INC"
else
    AETHER_INCLUDES="-I/usr/local/include/aether/runtime -I/usr/local/include/aether/runtime/actors -I/usr/local/include/aether/std -I/usr/local/include/aether/std/collections"
fi
# -L dir for -laether: take it from `ae cflags --libs`, else the Linux default.
AETHER_LIB_PATH="$(ae cflags --libs 2>/dev/null | tr ' ' '\n' | grep -E '^-L' | head -1 | sed 's/^-L//' || true)"
[ -n "$AETHER_LIB_PATH" ] || AETHER_LIB_PATH="/usr/local/lib/aether"

SOURCE="${1:?Usage: $0 <source.ae> [output_binary]}"
# Binaries always live under build/ (gitignored), never the repo root. A passed
# output name is reduced to its basename and re-anchored there, so
# `./build.sh x.ae foo` → build/foo — there's no way to drop an artifact in the
# tree root. Default is build/<source-basename>.
OUTPUT_NAME="$(basename "${2:-$(basename "$SOURCE" .ae)}")"
OUTPUT="build/${OUTPUT_NAME}"
C_FILE="${OUTPUT}.c"

# `ae cflags --libs` already carries -laether/-pthread/-lm, and each platform
# branch below also passes them explicitly so the link still works when `ae
# cflags` is unavailable. Passing both makes ld warn about duplicate libraries,
# so strip the overlap from the cflags side and keep the explicit baseline.
ae_libs() {
    ae cflags --libs 2>/dev/null | tr ' ' '\n' \
        | grep -vxE -e '-laether|-lm|-pthread' | tr '\n' ' '
}

# Contrib archives: `ae cflags --libs` can't emit these (ae doesn't see the
# program's import graph — upstream ask aether#1201), and aeb knows via the
# app's .build.ae — but build.sh must detect them itself. Grep the app's dir
# for contrib imports and link the matching installed archives.
CONTRIB_LIBS=""
if grep -rqs "import contrib.sqlite" "$(dirname "$SOURCE")"; then
    # The aether archive wraps the real sqlite3 — link both.
    CONTRIB_LIBS="$CONTRIB_LIBS -laether_sqlite -lsqlite3"
fi
if grep -rqs "import contrib.avcodec" "$(dirname "$SOURCE")"; then
    # Same shape as sqlite: our shim archive plus FFmpeg's own libraries.
    # swscale does the RGBA conversion and avutil carries the frame helpers,
    # so all four are needed together.
    CONTRIB_LIBS="$CONTRIB_LIBS -laether_avcodec -lavcodec -lavformat -lavutil -lswscale -lswresample"
fi
# ae2d.gl calls OpenGL, and says what that links in its own `when
# target.platform` lines, which `ae build` and aeb read and this script does
# not. macOS already has it (the backend links the OpenGL framework); Windows
# also needs the functions its opengl32 does not export (deps/ae2d/ae2d/gl_win32.c).
if grep -rqs "import ae2d.gl" "$(dirname "$SOURCE")"; then
    case "$(uname -s)" in
        Darwin) ;;
        MINGW*|MSYS*|CYGWIN*) CONTRIB_LIBS="$CONTRIB_LIBS $SCRIPT_DIR/deps/ae2d/ae2d/gl_win32.c -lopengl32" ;;
        *) CONTRIB_LIBS="$CONTRIB_LIBS -lGL" ;;
    esac
fi

# A missing source used to reach aetherc and come back as a bare "Error opening
# input file: No such file or directory", with no hint that the tree is one
# directory per example. Say which path was tried, and name the real one when a
# same-named example or app exists (issue #24).
if [ ! -f "$SOURCE" ]; then
    echo "Error: no such source file: $SOURCE" >&2
    base="$(basename "$SOURCE" .ae)"
    base="${base#example_}"
    for guess in "examples/$base/$base.ae" "apps/$base/$base.ae"; do
        if [ -f "$SCRIPT_DIR/$guess" ]; then
            echo "  Did you mean: ./build.sh $guess" >&2
            exit 1
        fi
    done
    echo "  Every example and app lives in its own directory:" >&2
    echo "    ./build.sh examples/<name>/<name>.ae" >&2
    echo "    ./build.sh apps/<name>/<name>.ae" >&2
    exit 1
fi

mkdir -p "$(dirname "$C_FILE")"
case "$SOURCE" in
    # Already C: the C-level suites (tests/test_widgets.c,
    # benchmarks/bench_widgets.c) link against the very same backend and libs
    # as an app, so they go through this script rather than a hand-rolled gcc
    # line in the README that nothing keeps honest.
    *.c|*.m)
        echo "Building $SOURCE (already C)"
        C_FILE="$SOURCE"; EXTRA_INCLUDES="-I$SCRIPT_DIR/tests" ;;
    *)
        echo "Compiling $SOURCE -> $C_FILE"
        # vg draws with ae2d, a package of its own under deps/ (a git
        # submodule): its root joins the module search path.
        if [ ! -f "$SCRIPT_DIR/deps/ae2d/ae2d/scene.ae" ]; then
            echo "aether-ui: deps/ae2d is empty; run: git -C $SCRIPT_DIR submodule update --init" >&2
            exit 1
        fi
        AETHER_LIB_DIR="${AETHER_LIB_DIR:+$AETHER_LIB_DIR:}$SCRIPT_DIR/deps/ae2d" "$AETHERC" "$SOURCE" "$C_FILE" ;;
esac
EXTRA_INCLUDES="${EXTRA_INCLUDES:-}"

# The AetherUIDriver control server is a listening socket, and must not ship in
# a release binary, so it is OUT of the build by default, as it is on the aeb
# path (build_support/aetherui/module.ae, control_source) and in
# tools/ios-app.sh and tools/android-apk.sh. A test build opts in with
# AETHER_UI_WITH_DRIVER=1; ci.sh exports it, and the driver-backed test scripts
# set it themselves. Without it the app links aether_ui_no_control.c, the same
# API as no-ops, and never opens a port.
if [ -n "${AETHER_UI_WITH_DRIVER:-}" ]; then
    echo "Control: AetherUIDriver linked (AETHER_UI_WITH_DRIVER is set)"
else
    echo "Control: none (set AETHER_UI_WITH_DRIVER=1 to link the AetherUIDriver)"
fi

# Which backend sources, cflags and libraries this OS needs comes from
# tools/ui-flags, the same answer a non-aeb consumer's Makefile reads, so there
# is one copy of it outside aeb (build_support/aetherui/module.ae keeps the
# aeb one). It fails, saying why, on an OS with no backend or a Linux box
# without GTK4; the platform arms below add only how to compile.
UI_SOURCES="$("$SCRIPT_DIR/tools/ui-flags" --sources)" || exit 1
UI_CFLAGS="$("$SCRIPT_DIR/tools/ui-flags" --cflags)" || exit 1
UI_LIBS="$("$SCRIPT_DIR/tools/ui-flags" --libs)" || exit 1

# How the C is optimised: AETHER_UI_OPT, words for the C compiler, "-O2" say
# for an app that does real work of its own. Left out it is -O0, the quickest
# to build (Windows builds at -O2).
OS="$(uname -s)"
case "$OS" in
    Darwin)
        echo "Platform: macOS (AppKit)"
        # AETHER_LIBS pulls in libaether's transitive deps (PCRE2 / SSL / zlib /
        # …) via `ae cflags --libs`. Apps importing std.regex-using modules need
        # -lpcre2-8 at link time; plain -laether doesn't pull it in (same as the
        # Linux branch — falling_blocks / rubiks_cube hit this on the Mac).
        AETHER_LIBS="$(ae_libs)"
        clang ${AETHER_UI_OPT:--O0} -g $UI_CFLAGS \
            $AETHER_INCLUDES $EXTRA_INCLUDES \
            "$C_FILE" $UI_SOURCES \
            -L"$AETHER_LIB_PATH" -laether \
            -o "$OUTPUT" \
            $UI_LIBS -pthread -lm \
            $AETHER_LIBS $CONTRIB_LIBS
        ;;
    Linux|FreeBSD)
        echo "Platform: $OS (GTK4)"
        # C compiler: honor $CC, else gcc on Linux, clang on FreeBSD (whose
        # base system ships clang, not gcc). Mirrors ae build's $AE_CC/$CC.
        CC_BIN="${CC:-}"
        if [ -z "$CC_BIN" ]; then
            if [ "$OS" = "FreeBSD" ]; then CC_BIN=clang; else CC_BIN=gcc; fi
        fi
        # libnotify is optional — if present, the GTK4 backend wires real
        # OS notifications via NotifyNotification; otherwise notify*()
        # land in the registry only (still drivable via AetherUIDriver).
        # ui-flags probes it and carries -DAEUI_HAVE_LIBNOTIFY=1 when found.
        #
        # GDBus for StatusNotifierItem + DBusMenu is part of GIO, which
        # is a transitive dep of GTK4 — no extra pkg-config probe needed.
        #
        # AETHER_LIBS pulls in libaether's transitive deps (PCRE2 / SSL /
        # zlib / nghttp2) via `ae cflags --libs`. Examples that import
        # std.regex-using modules (e.g. the AeVG port's rasterize/parser)
        # need -lpcre2-8 at link time; plain -laether doesn't pull it in.
        AETHER_LIBS="$(ae_libs)"
        "$CC_BIN" ${AETHER_UI_OPT:--O0} -g -pipe \
            $UI_CFLAGS \
            $AETHER_INCLUDES $EXTRA_INCLUDES \
            "$C_FILE" $UI_SOURCES \
            -L"$AETHER_LIB_PATH" -laether \
            -o "$OUTPUT" \
            -pthread -lm $UI_LIBS $AETHER_LIBS $CONTRIB_LIBS
        ;;
    MINGW*|MSYS*|CYGWIN*)
        echo "Platform: Windows (native Win32)"
        OUT_EXE="${OUTPUT}.exe"
        [[ "$OUTPUT" != *.exe ]] && ACTUAL_OUT="$OUT_EXE" || ACTUAL_OUT="$OUTPUT"
        # AETHER_LIBS mirrors the Linux/mac branches: `ae cflags --libs`
        # emits libaether's transitive deps AND any installed contrib
        # archives (-laether_sqlite for LisMusic, ssl/pcre2/...). The
        # explicit -lssl/-lcrypto/-lpcre2-8 stay as a fallback for boxes
        # where `ae cflags` predates --libs.
        #
        # `ae cflags --libs` on MINGW ENDS in -Wl,-Bstatic (it switches to
        # dynamic for -lfyaml and back). Anything after it resolves to a
        # static archive, so -lavcodec picked MSYS2's libavcodec.a and then
        # wanted every codec dependency it carries (iconv, zlib, ...):
        # video_frame never linked on Windows. Contrib libraries go back to
        # the default search (import library first, else the archive).
        AETHER_LIBS="$(ae_libs)"
        # The manifest `ae build` links into every program: it reads its UTF-8
        # strings as UTF-8, so it can open café.txt. In releases from 0.1027.0.
        MANIFEST="$AETHER_LIB_PATH/aether_manifest.o"
        [ -f "$MANIFEST" ] || MANIFEST=""
        gcc ${AETHER_UI_OPT:--O2} -g -pipe \
            $AETHER_INCLUDES $EXTRA_INCLUDES \
            $UI_CFLAGS "$C_FILE" $UI_SOURCES ${MANIFEST:+"$MANIFEST"} \
            -L"$AETHER_LIB_PATH" -laether \
            -o "$ACTUAL_OUT" \
            $UI_LIBS -lpcre2-8 -lssl -lcrypto -pthread -lm \
            $AETHER_LIBS ${CONTRIB_LIBS:+-Wl,-Bdynamic $CONTRIB_LIBS}
        OUTPUT="$ACTUAL_OUT"
        ;;
    *)
        echo "Error: Unsupported platform '$OS'."
        echo "Aether UI supports macOS (AppKit), Linux and FreeBSD (GTK4), and Windows (Win32)."
        exit 1
        ;;
esac

echo "Built: $OUTPUT"
