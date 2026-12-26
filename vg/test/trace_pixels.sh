#!/bin/sh
# trace_pixels.sh [check|update|print] — vg's own rasteriser must draw the
# reference scenes (vg/test/scenes.ae) to the same bytes on every machine,
# compiler and optimisation level.
#
#   check    build and run trace_pixels, compare with trace_pixels.golden
#            (the default; exit 1 and the differing lines on a difference)
#   update   write what this machine gives as the new golden file
#   print    only print the lines
#
# CC and TRACE_CFLAGS choose the C compiler and add flags (-O0, -mavx2 -mfma):
# ci.sh runs it optimised and at -O0. The flags of `ae cflags` are always
# used, -ffp-contract=off among them: without it a compiler fuses a multiply
# and an add wherever the machine can (always on arm64), the fused step
# rounds differently, and the pixels differ.
set -e
cd "$(dirname "$0")/../.."
mode="${1:-check}"
out="${TRACE_OUT:-build}"
mkdir -p "$out"
aetherc --lib . --lib deps/ae2d vg/test/trace_pixels.ae "$out/trace_pixels.c" > "$out/trace_pixels.log" 2>&1 || { cat "$out/trace_pixels.log"; exit 1; }
# shellcheck disable=SC2046
${CC:-cc} -w ${TRACE_CFLAGS:--O2} "$out/trace_pixels.c" vg/test/text_metrics_stub.c $(ae cflags) -o "$out/trace_pixels" >> "$out/trace_pixels.log" 2>&1 || { tail -20 "$out/trace_pixels.log"; exit 1; }
"$out/trace_pixels" | tr -d '\r' > "$out/trace_pixels.txt"
case "$mode" in
    print)  cat "$out/trace_pixels.txt" ;;
    update) cp "$out/trace_pixels.txt" vg/test/trace_pixels.golden; echo "  wrote vg/test/trace_pixels.golden" ;;
    *)  if diff vg/test/trace_pixels.golden "$out/trace_pixels.txt" > "$out/trace_pixels.diff"; then
            echo "  OK   trace_pixels (${TRACE_CFLAGS:--O2}): $(wc -l < "$out/trace_pixels.txt" | tr -d ' ') scenes, the same bytes"
        else
            echo "  FAIL trace_pixels (${TRACE_CFLAGS:--O2}): not the bytes of trace_pixels.golden"
            sed 's/^/       /' "$out/trace_pixels.diff"
            exit 1
        fi ;;
esac
