#!/bin/sh
# gpu_bench.sh — build and run benchmarks/gpu_bench.ae on this machine's
# OpenGL, alone and bounded. Nothing else should be running on the machine.
# GPU_BENCH_MS as gpu_bench.ae says; BENCH_TIMEOUT seconds (default 300)
# ends a run that hangs.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
case "$(uname -s)" in
    Darwin) LIBS="-framework OpenGL"; DEFS="-DGL_SILENCE_DEPRECATION" ;;
    *) LIBS="-lEGL -lGL"; DEFS="" ;;
esac
aetherc --lib . --lib deps/ae2d benchmarks/gpu_bench.ae build/gpu_bench.c > build/gpu_bench.log 2>&1 || { cat build/gpu_bench.log; exit 1; }
# shellcheck disable=SC2046,SC2086
${CC:-cc} -w -O2 $DEFS build/gpu_bench.c deps/ae2d/tests/gl/glctx.c deps/ae2d/vg/test/text_metrics_stub.c $(ae cflags) $LIBS -o build/gpu_bench >> build/gpu_bench.log 2>&1 || { tail -20 build/gpu_bench.log; exit 1; }
if command -v timeout >/dev/null 2>&1; then timeout "${BENCH_TIMEOUT:-300}" build/gpu_bench
else build/gpu_bench; fi
