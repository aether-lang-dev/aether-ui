#!/bin/sh
# scene_bench.sh — build and run benchmarks/scene_bench.ae, alone and bounded.
# Nothing else should be running on the machine. SCENE_BENCH_MS
# as scene_bench.ae says; BENCH_TIMEOUT seconds (default 300) ends a run that hangs.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
aetherc --lib . --lib deps/ae2d benchmarks/scene_bench.ae build/scene_bench.c > build/scene_bench.log 2>&1 || { cat build/scene_bench.log; exit 1; }
# shellcheck disable=SC2046
${CC:-cc} -w -O2 build/scene_bench.c deps/ae2d/vg/test/text_metrics_stub.c $(ae cflags) -o build/scene_bench >> build/scene_bench.log 2>&1 || { tail -20 build/scene_bench.log; exit 1; }
if command -v timeout >/dev/null 2>&1; then timeout "${BENCH_TIMEOUT:-300}" build/scene_bench
else build/scene_bench; fi
