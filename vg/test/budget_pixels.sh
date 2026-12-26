#!/bin/sh
# budget_pixels.sh [check|update|print] — what each reference scene asks of
# vg's own rasteriser: shapes filled, the edges they are made of, rows
# composited and pixels looked at. Exact, and the same on every machine, so
# it can be held to a file where a time cannot: budget_pixels.golden.
#
# A change that makes a scene cost more (a curve cut into more chords, a row
# looked at wider than it need be) shows here as a number that grew, whatever
# the machine it is run on. One that makes a scene cost less shows too:
# `update` then keeps it. Read a difference before updating: the file is the
# record of what a scene is allowed to cost.
set -e
cd "$(dirname "$0")/../.."
mode="${1:-check}"
out="${TRACE_OUT:-build}"
mkdir -p "$out"
aetherc --lib . --lib deps/ae2d vg/test/trace_pixels.ae "$out/budget_pixels.c" > "$out/budget_pixels.log" 2>&1 || { cat "$out/budget_pixels.log"; exit 1; }
# shellcheck disable=SC2046
${CC:-cc} -w -O2 "$out/budget_pixels.c" vg/test/text_metrics_stub.c $(ae cflags) -o "$out/budget_pixels" >> "$out/budget_pixels.log" 2>&1 || { tail -20 "$out/budget_pixels.log"; exit 1; }
TRACE_BUDGET=1 "$out/budget_pixels" | tr -d '\r' > "$out/budget_pixels.txt"
case "$mode" in
    print)  cat "$out/budget_pixels.txt" ;;
    update) cp "$out/budget_pixels.txt" vg/test/budget_pixels.golden; echo "  wrote vg/test/budget_pixels.golden" ;;
    *)  if diff vg/test/budget_pixels.golden "$out/budget_pixels.txt" > "$out/budget_pixels.diff"; then
            echo "  OK   budget_pixels: $(wc -l < "$out/budget_pixels.txt" | tr -d ' ') scenes cost what they are allowed"
        else
            echo "  FAIL budget_pixels: a scene's work is not budget_pixels.golden's (< allowed, > now)"
            sed 's/^/       /' "$out/budget_pixels.diff"
            exit 1
        fi ;;
esac
