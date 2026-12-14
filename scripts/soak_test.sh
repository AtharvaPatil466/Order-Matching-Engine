#!/usr/bin/env bash
# Soak OrderEngine as docs/Runbook.md deploys it, through tools/SoakHarness.
# Runbook §12 says what each check means, its threshold, and how to read the
# summary.
#
# Usage: scripts/soak_test.sh short|long [--out DIR] [SoakHarness flags...]
#   short  6 min, kill -9 every 2 min, 10 s intervals: a functional check
#          (also ctest -L soak). Too short to judge footprint or drift.
#   long   24 h 30 min, kill -9 every 4 h, 60 s intervals: the soak. Spans the
#          next day's pre-open and open; start it soon after 00:00 UTC, or the
#          market stays closed from 23:58 UTC until the next day's pre-open.
# Flags after the mode override the preset (e.g. --rate 500, --port-base 30240).
# The same command runs on macOS and Linux. It builds OrderEngine and
# SoakHarness in $BUILD_DIR (default build/) first. Exit: 0 PASS, 1 FAIL,
# 2 the harness could not run.

set -euo pipefail

MODE="${1:-}"
case "$MODE" in
    short) PRESET=(--minutes 6 --interval 10 --warmup-min 1 --restart-every-min 2) ;;
    long)  PRESET=(--minutes 1470 --interval 60 --warmup-min 10 --restart-every-min 240) ;;
    *) echo "usage: $0 short|long [--out DIR] [SoakHarness flags...]" >&2; exit 2 ;;
esac
shift

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
OUT="$ROOT/soak_results/$MODE-$(date -u +%Y%m%dT%H%M%SZ)"
ARGS=()
while [ $# -gt 0 ]; do
    if [ "$1" = "--out" ] && [ $# -gt 1 ]; then OUT="$2"; shift 2; else ARGS+=("$1"); shift; fi
done

[ -f "$BUILD_DIR/CMakeCache.txt" ] || cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" --target OrderEngine SoakHarness --parallel 4

echo "soak ($MODE): output in $OUT"
exec "$BUILD_DIR/tools/SoakHarness" --engine "$BUILD_DIR/OrderEngine" --out "$OUT" \
    "${PRESET[@]}" ${ARGS[@]+"${ARGS[@]}"}
