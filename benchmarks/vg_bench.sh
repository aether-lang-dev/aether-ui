#!/bin/sh
# vg_bench.sh — build and run benchmarks/vg_bench.ae, alone and bounded.
# Nothing else should be running on the machine. VG_BENCH_MS, VG_BENCH_ONLY
# as vg_bench.ae says; BENCH_TIMEOUT seconds (default 300) ends a run that hangs.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
aetherc --lib . --lib deps/ae2d benchmarks/vg_bench.ae build/vg_bench.c > build/vg_bench.log 2>&1 || { cat build/vg_bench.log; exit 1; }
# shellcheck disable=SC2046
${CC:-cc} -w -O2 build/vg_bench.c deps/ae2d/vg/test/text_metrics_stub.c $(ae cflags) -o build/vg_bench >> build/vg_bench.log 2>&1 || { tail -20 build/vg_bench.log; exit 1; }
if command -v timeout >/dev/null 2>&1; then timeout "${BENCH_TIMEOUT:-300}" build/vg_bench
else build/vg_bench; fi
