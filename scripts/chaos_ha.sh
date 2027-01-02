#!/usr/bin/env bash
# Three OrderEngine nodes in a quorum under load and faults, and a checker of
# everything their clients and one feed subscriber were told (tools/ChaosHarness.cpp; docs/Runbook.md §10).
#
# Usage: scripts/chaos_ha.sh [all|self-test|phase1|run|copies|regress|nightly] [ChaosHarness flags...]
#   self-test  the checker's rules on planted violations, and the proxy (seconds)
#   phase1     the asynchronous pair of phase 1: quiet, it must PASS; cut in two
#              with a promotion, it must FAIL, for the orders it lost (a minute)
#   run        $SECONDS_OF_FAULTS (default 300) of faults with seed $SEED; then
#              TLC checks that the nodes' traces are a behaviour of the spec
#              (spec/replication_trace.py). Without java and tla2tools.jar that
#              is skipped, loudly, and is a failure with TRACE_CHECK=required
#   copies     two minutes with journals so small that a node that was down, or
#              lost its disk, needs the primary's files; a run without one fails
#   regress    the seeds that found a bug, by the bug's name (100 s each)
#   all        self-test, phase1, run and copies (the default; CI on every push)
#   nightly    regress, then $ROUNDS (default 12) runs, each with a new random seed, by turns
#              with a witness and with three books, and with small checkpoints
# The seed is printed first and is in summary.txt: SEED=N scripts/chaos_ha.sh run
# gives the same schedule of faults and orders. (Not the same timing.)
#
# Builds in $BUILD_DIR (default build/), writes to $OUT (default
# chaos_results/<UTC time>). Loopback ports 30400-30461 (--port-base).
# Exit: 0 PASS, 1 FAIL, 2 the harness could not run.

set -euo pipefail

MODE="${1:-all}"
case "$MODE" in
    all|self-test|phase1|run|copies|regress|nightly) [ $# -eq 0 ] || shift ;;
    --*) MODE=all ;;
    *) echo "usage: $0 [all|self-test|phase1|run|copies|regress|nightly] [ChaosHarness flags...]" >&2; exit 2 ;;
esac

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="$(mkdir -p "${BUILD_DIR:-$ROOT/build}" && cd "${BUILD_DIR:-$ROOT/build}" && pwd)"
OUT="${OUT:-$ROOT/chaos_results/$(date -u +%Y%m%dT%H%M%SZ)}"
SEED="${SEED:-1}"

[ -f "$BUILD_DIR/CMakeCache.txt" ] || cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" --target OrderEngine ChaosHarness SlowDisk --parallel 4
SLOW_DISK="$(ls "$BUILD_DIR"/tools/libSlowDisk.* | head -1)"

harness() {   # NAME FLAGS...
    local name="$1"; shift
    echo "── $name: output in $OUT/$name"
    "$BUILD_DIR/tools/ChaosHarness" --engine "$BUILD_DIR/OrderEngine" --slow-disk "$SLOW_DISK" \
        --out "$OUT/$name" "$@"
}

phase1() {
    harness phase1-quiet --phase1 --quiet --seconds 5 "$@"
    local rc=0 lost="$OUT/phase1-partition"
    harness phase1-partition --phase1 "$@" || rc=$?
    # The reasons that are phase 1's, by name: any other failure is ours.
    if [ "$rc" -ne 1 ] || ! grep -q '^reason: ack_without_quorum ' "$lost/summary.txt" ||
       ! grep -q '^reason: ack_from_deposed ' "$lost/summary.txt" ||
       ! grep -q 'acknowledged by node-a, is not on node-b' "$lost/violations.txt"; then
        echo "phase1 FAILED: the checker must catch the orders an asynchronous pair loses (exit $rc)" >&2
        exit 1
    fi
    echo "phase1: the asynchronous pair lost acknowledged orders and was caught, as it must be"
}

run() {   # NAME SEED FLAGS...
    local name="$1" seed="$2"; shift 2
    echo "seed $seed: replay with SEED=$seed scripts/chaos_ha.sh run $*"
    harness "$name" --seconds "${SECONDS_OF_FAULTS:-300}" --seed "$seed" "$@" || return 1
    traces "$name"
}

# The checker sees what clients see; this, whether each node kept to the model.
traces() {   # NAME
    local rc=0
    echo "── $1: the nodes' traces against spec/ReplicatedJournalVote.tla"
    local who=()
    ! grep -q '^nodes: two and a witness$' "$OUT/$1/summary.txt" || who=(--witness node-c)
    python3 "$ROOT/spec/replication_trace.py" --keep "$OUT/$1/tlc" ${who[@]+"${who[@]}"} "$OUT/$1"/node-*/trace.jsonl || rc=$?
    if [ "$rc" -eq 2 ] && [ "${TRACE_CHECK:-}" != required ]; then
        echo "WARNING: the traces were NOT checked"
        return 0
    fi
    return "$rc"
}

# Seed 1, 100 s, a witness, found both of these on 2026-12-23:
#   two-primaries-after-heal  neither of two primaries dialled the other, so the
#                             old one never stepped down (not_settled)
#   voter-stays-with-old      a voter kept following the primary it had voted
#                             out, so the new one had no quorum for up to 10 s
# Seed 2, 100 s, a witness:
#   witness-ahead             the witness alone had the last orders, and with the
#                             old primary gone nobody could be promoted
# They were found before clients sent kill switches, so they send none.
regress() {
    local name=regress-two-primaries-after-heal-and-voter-stays-with-old
    SECONDS_OF_FAULTS=100 run "$name" 1 --no-kills "$@" || return 1
    # The harness asks again, so the second would pass unseen: here it may not.
    grep -q '^votes won with no quorum yet (asked again): 0$' "$OUT/$name/summary.txt" ||
        { echo "FAIL: $name: a node won a vote and then waited for a quorum" >&2; return 1; }
    name=regress-witness-ahead
    SECONDS_OF_FAULTS=100 run "$name" 2 --no-kills "$@" || return 1
    grep -q 'handed its records on [1-9]' "$OUT/$name/summary.txt" ||
        { echo "FAIL: $name: the witness was never ahead, so this run shows nothing" >&2; return 1; }
}

copies() {   # three books on an even seed, else a witness
    local shape=(--journal-max-mb 1)
    [ $((SEED % 2)) -eq 1 ] || shape+=(--engines 3)
    SECONDS_OF_FAULTS=120 run "copies-seed-$SEED" "$SEED" "${shape[@]}" "$@" || return 1
    grep -q "that took the primary's files: [1-9]" "$OUT/copies-seed-$SEED/summary.txt" ||
        { echo "FAIL: no node needed the primary's files, so this run shows nothing" >&2; return 1; }
}

nightly() {
    local failed=0 seed
    regress || failed=1
    for round in $(seq 1 "${ROUNDS:-12}"); do
        seed="$(od -An -N4 -tu4 /dev/urandom | tr -d ' ')"
        local shape=()
        [ $((round % 2)) -eq 1 ] || shape+=(--engines 3)
        [ $((round % 3)) -ne 0 ] || shape+=(--journal-max-mb 1)
        # ${a[@]+...}: an empty array is unset to bash 3 under set -u.
        run "round-$round-seed-$seed" "$seed" ${shape[@]+"${shape[@]}"} "$@" || failed=$((failed + 1))
    done
    [ "$failed" -eq 0 ] || { echo "FAIL: $failed runs; each summary has its seed" >&2; exit 1; }
}

case "$MODE" in self-test|all) "$BUILD_DIR/tools/ChaosHarness" --self-test ;; esac
case "$MODE" in phase1) phase1 "$@" ;; all) phase1 ;; esac
[ "$MODE" != regress ] || regress "$@"
case "$MODE" in run|all) run "seed-$SEED" "$SEED" "$@" ;; esac
case "$MODE" in copies|all) copies "$@" ;; esac
[ "$MODE" != nightly ] || nightly "$@"
echo "PASS: chaos-ha ($MODE)"
