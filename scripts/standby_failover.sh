#!/usr/bin/env bash
# kill -9 a primary OrderEngine under load, promote its standby, and check what
# was lost: exactly the acknowledged orders past the last record the standby
# had, with every client resuming after its last report without a gap or a
# repeat. tools/FailoverHarness.cpp lists the checks, docs/Runbook.md §10 the
# procedure it follows.
#
# Usage: scripts/standby_failover.sh [all|failover|self-test] [FailoverHarness flags...]
#   failover   twice: the standby keeping up, then down for the 3 s before
#              the kill, so that acknowledged orders are unshipped when it comes
#   self-test  the same with one record taken out of the standby's journal:
#              passes only if the harness then fails, and for that reason
#   all        both (the default; about two minutes)
# It builds OrderEngine and FailoverHarness in $BUILD_DIR (default build/) and
# writes to $OUT (default failover_results/<UTC time>). Loopback ports 30300-30305
# (--port-base). Exit: 0 PASS, 1 FAIL, 2 the harness could not run.

set -euo pipefail

MODE="${1:-all}"
case "$MODE" in
    all|failover|self-test) [ $# -eq 0 ] || shift ;;
    --*) MODE=all ;;
    *) echo "usage: $0 [all|failover|self-test] [FailoverHarness flags...]" >&2; exit 2 ;;
esac

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build}"
OUT="${OUT:-$ROOT/failover_results/$(date -u +%Y%m%dT%H%M%SZ)}"

[ -f "$BUILD_DIR/CMakeCache.txt" ] || cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" --target OrderEngine FailoverHarness --parallel 4

harness() {   # NAME FLAGS...
    local name="$1"; shift
    echo "── $name: output in $OUT/$name"
    "$BUILD_DIR/tools/FailoverHarness" --engine "$BUILD_DIR/OrderEngine" --out "$OUT/$name" "$@"
}

if [ "$MODE" != self-test ]; then
    harness keeping-up --behind-sec 0 "$@"
    harness lagging --behind-sec 3 "$@"
fi
if [ "$MODE" != failover ]; then
    rc=0
    harness skipped-record --behind-sec 3 --inject-skip 1 "$@" || rc=$?
    summary="$OUT/skipped-record/summary.txt"
    if [ "$rc" -ne 1 ] || ! grep -q '^reason: standby_record_differs ' "$summary" ||
       ! grep -q '^reason: acked_order_missing ' "$summary"; then
        echo "self-test FAILED: a standby that skipped a record must fail both the journal and the" >&2
        echo "acknowledged-order checks (exit $rc)" >&2
        exit 1
    fi
    echo "self-test: a standby that skipped a record was caught, as it must be"
fi
echo "PASS: standby failover ($MODE)"
