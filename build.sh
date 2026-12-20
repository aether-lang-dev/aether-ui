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
# The include flags: -I and, since Aether 0.801.0, `-idirafter DIR` pairs (ae
# cflags moved the runtime/std header dirs there, so an -I-only filter drops
# aether_panic.h and friends).
AETHER_CFLAGS_INC="$(ae cflags 2>/dev/null | tr ' ' '\n' | awk 'p{print;p=0;next} /^-idirafter$/{print;p=1;next} /^-I/{print}' | tr '\n' ' ' || true)"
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
        "$AETHERC" "$SOURCE" "$C_FILE" ;;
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
    CONTROL_SRC="$SCRIPT_DIR/backend/aether_ui_test_server.c"
    echo "Control: AetherUIDriver linked (AETHER_UI_WITH_DRIVER is set)"
else
    CONTROL_SRC="$SCRIPT_DIR/backend/aether_ui_no_control.c"
    echo "Control: none (set AETHER_UI_WITH_DRIVER=1 to link the AetherUIDriver)"
fi

OS="$(uname -s)"
case "$OS" in
    Darwin)
        echo "Platform: macOS (AppKit)"
        # AETHER_LIBS pulls in libaether's transitive deps (PCRE2 / SSL / zlib /
        # …) via `ae cflags --libs`. Apps importing std.regex-using modules need
        # -lpcre2-8 at link time; plain -laether doesn't pull it in (same as the
        # Linux branch — falling_blocks / rubiks_cube hit this on the Mac).
        AETHER_LIBS="$(ae_libs)"
        clang -O0 -g -fobjc-arc \
            $AETHER_INCLUDES $EXTRA_INCLUDES \
            "$C_FILE" "$SCRIPT_DIR/backend/aether_ui_macos.m" \
            "$CONTROL_SRC" \
            "$SCRIPT_DIR/backend/aether_ui_system_extras.c" \
            -L"$AETHER_LIB_PATH" -laether \
            -o "$OUTPUT" \
            -framework AppKit -framework Foundation -framework QuartzCore \
            -framework CoreText -framework ImageIO -framework OpenGL -pthread -lm \
            $AETHER_LIBS $CONTRIB_LIBS
        ;;
    Linux|FreeBSD)
        if ! pkg-config --exists gtk4 2>/dev/null; then
            echo "Error: GTK4 dev libraries not found."
            [ "$OS" = "FreeBSD" ] && echo "  FreeBSD: pkg install gtk4 pkgconf; ensure a zlib.pc exists for freetype2->zlib."
            exit 1
        fi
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
        LIBNOTIFY_CFLAGS=""
        LIBNOTIFY_LIBS=""
        if pkg-config --exists libnotify 2>/dev/null; then
            LIBNOTIFY_CFLAGS="-DAEUI_HAVE_LIBNOTIFY=1 $(pkg-config --cflags libnotify)"
            LIBNOTIFY_LIBS="$(pkg-config --libs libnotify)"
        fi
        # GDBus for StatusNotifierItem + DBusMenu is part of GIO, which
        # is a transitive dep of GTK4 — no extra pkg-config probe needed.
        #
        # AETHER_LIBS pulls in libaether's transitive deps (PCRE2 / SSL /
        # zlib / nghttp2) via `ae cflags --libs`. Examples that import
        # std.regex-using modules (e.g. the AeVG port's rasterize/parser)
        # need -lpcre2-8 at link time; plain -laether doesn't pull it in.
        AETHER_LIBS="$(ae_libs)"
        "$CC_BIN" -O0 -g -pipe \
            $(pkg-config --cflags gtk4) \
            $(pkg-config --cflags epoxy) \
            $AETHER_INCLUDES $EXTRA_INCLUDES \
            $LIBNOTIFY_CFLAGS \
            "$C_FILE" "$SCRIPT_DIR/backend/aether_ui_gtk4.c" \
            "$CONTROL_SRC" \
            "$SCRIPT_DIR/backend/aether_ui_system_extras.c" \
            "$SCRIPT_DIR/backend/aether_ui_sni.c" \
            -L"$AETHER_LIB_PATH" -laether \
            -o "$OUTPUT" \
            -pthread -lm $(pkg-config --libs gtk4) $(pkg-config --libs epoxy) $LIBNOTIFY_LIBS $AETHER_LIBS $CONTRIB_LIBS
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
        gcc -O2 -g -pipe \
            $AETHER_INCLUDES $EXTRA_INCLUDES \
            "$C_FILE" "$SCRIPT_DIR/backend/aether_ui_win32.c" \
            "$CONTROL_SRC" \
            "$SCRIPT_DIR/backend/aether_ui_system_extras.c" \
            -L"$AETHER_LIB_PATH" -laether \
            -o "$ACTUAL_OUT" \
            -luser32 -lgdi32 -lgdiplus -lmsimg32 -lcomctl32 -lcomdlg32 \
            -lshell32 -lole32 -loleaut32 -luuid -loleacc -ldwmapi -luxtheme \
            -lws2_32 -lbcrypt -lpcre2-8 -lssl -lcrypto -pthread -lm \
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
