#!/bin/sh
# vgcore/gltest/run.sh — build gl_check with this machine's OpenGL and run it.
#
#   sh vgcore/gltest/run.sh
#
# Exit 0: passed, or there is no OpenGL to test with here (it says which, on
# a line starting SKIP). Exit 1: it ran and failed, or did not build where it
# should have.
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT" || exit 1
CC="${HOST_CC:-cc}"
MORE=""
mkdir -p build
case "$(uname -s)" in
    Darwin) LIBS="-framework OpenGL"; DEFS="-DGL_SILENCE_DEPRECATION" ;;
    Linux|FreeBSD|NetBSD|OpenBSD)
        LIBS="-lEGL -lGL"; DEFS=""
        if ! printf '#include <EGL/egl.h>\nint main(void){return 0;}\n' | "$CC" -x c - $LIBS -o build/gl_probe 2>/dev/null; then
            echo "SKIP vgcore.gl: no EGL and OpenGL to build against here"
            exit 0
        fi ;;
    MINGW*|MSYS*) LIBS="-lopengl32 -lgdi32 -luser32"; DEFS=""; MORE="vgcore/gl_win32.c" ;;
    *) echo "SKIP vgcore.gl: not written for $(uname -s)"; exit 0 ;;
esac
if ! aetherc --lib "$ROOT" vgcore/gltest/gl_check.ae build/gl_check.c > build/gl_check.log 2>&1; then
    echo "FAIL vgcore.gl: gl_check.ae did not compile"; grep -A6 "^error" build/gl_check.log | head -30; exit 1
fi
if ! "$CC" -w -O2 $DEFS build/gl_check.c vgcore/gltest/glctx.c $MORE $(ae cflags) $LIBS -o build/gl_check >> build/gl_check.log 2>&1; then
    echo "FAIL vgcore.gl: gl_check did not link"; tail -15 build/gl_check.log; exit 1
fi
./build/gl_check > build/gl_check.out 2>&1
rc=$?
if [ "$rc" = 77 ]; then echo "SKIP vgcore.gl: $(tail -1 build/gl_check.out)"; exit 0; fi
if [ "$rc" != 0 ]; then echo "FAIL vgcore.gl"; tail -25 build/gl_check.out; exit 1; fi
echo "OK   vgcore.gl: $(grep -c PASS build/gl_check.out) checks on $(sed -n 1p build/gl_check.out | sed 's/^OpenGL: //')"
