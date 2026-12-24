#!/bin/sh
# JournalReplayCLI --dump-orders and TimeMachine show every order in a journal.
#
# WHAT WAS WRONG. Both replayed after engine.start(), which freezes the set of
# books: orders of any symbol but 0 were dropped, counted as replayed, and the
# exit code was 0. A path that did not exist was created empty and reported as
# an empty book. The Runbook sends an operator to this tool after a crash.
#
# Also: an engine whose admin port is taken exits 1. Its workers are running by
# then and call into the order port, which used to be destroyed first.
#
# Usage: journal_replay_cli.sh <OrderEngine> <JournalReplayCLI> <TimeMachine>

set -u
unset OB_JOURNAL_PATH OB_CONFIG_PATH OB_NODE_ROLE OB_ADMIN_TOKEN OB_ADMIN_NO_AUTH OB_ADMIN_BIND
export OB_NO_PARTICIPANT_AUTH=1 OB_GATEWAY_PORT=0 OB_NO_PRICE_BAND=1 OB_NO_RISK_LIMITS=1
export OB_CHAOS_INJECT=1 OB_CHAOS_TOKEN=test-only

ENGINE="$1" CLI="$2" MACHINE="$3"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/ob_cli.XXXXXX")" || exit 1
EPID=""
trap '[ -n "$EPID" ] && kill -9 "$EPID" 2>/dev/null; rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $*"; cat "$TMP"/*.log; exit 1; }

# A free admin port: an engine that finds its own taken exits, so try the next.
PORT=27850
while :; do
    "$ENGINE" --journal "$TMP/a.wal" --admin-no-auth --symbols 2 --port "$PORT" > "$TMP/a.log" 2>&1 &
    EPID=$!
    i=0
    while kill -0 "$EPID" 2>/dev/null && ! grep -q "Order Gateway listening" "$TMP/a.log"; do
        i=$((i + 1)); [ "$i" -lt 200 ] || fail "never ready"
        sleep 0.1
    done
    kill -0 "$EPID" 2>/dev/null && break
    PORT=$((PORT + 1)); [ "$PORT" -lt 27858 ] || fail "no usable admin port"
done

python3 - "$PORT" <<'PY' || fail "could not place the orders"
import json, sys, time, urllib.request
def get(path):
    r = urllib.request.Request(f"http://127.0.0.1:{sys.argv[1]}{path}", headers={"X-Chaos-Token": "test-only"})
    return json.loads(urllib.request.urlopen(r, timeout=5).read())
for oid, sym, price, qty, side in ((7, 0, 100050, 25, 0), (9, 0, 100050, 4, 0), (8, 1, 100060, 5, 1)):
    assert get(f"/chaos/order?orderId={oid}&participantId={oid}&symbolId={sym}&price={price}&qty={qty}&side={side}")["accepted"]
for sym, side, qty in ((0, "bids", 29), (1, "asks", 5)):
    for _ in range(200):
        if [lv["qty"] for lv in get(f"/book?symbolId={sym}")[side]] == [qty]: break
        time.sleep(0.05)
    else: sys.exit(f"symbol {sym} never held {qty}")
PY

"$ENGINE" --journal "$TMP/b.wal" --admin-no-auth --symbols 2 --port "$PORT" > "$TMP/b.log" 2>&1
rc=$?
[ "$rc" -eq 1 ] || fail "an engine whose admin port is taken exited $rc, want 1"

kill -TERM "$EPID"; wait "$EPID"; EPID=""

cat > "$TMP/want" <<'WANT'
sym=0 oid=7 pid=7 BUY  p=100050 q=25
sym=0 oid=9 pid=9 BUY  p=100050 q=4
sym=1 oid=8 pid=8 SELL p=100060 q=5
Total: 3
WANT
"$CLI" --journal "$TMP/a.wal" --dump-orders > "$TMP/dump.log" 2>&1 || fail "--dump-orders failed"
grep -E '^(sym=|Total)' "$TMP/dump.log" | diff "$TMP/want" - || fail "--dump-orders is not the book"

"$MACHINE" --journal "$TMP/a.wal" > "$TMP/machine.log" 2>&1 || fail "TimeMachine failed"
grep -q '^Symbol 1:' "$TMP/machine.log" || fail "TimeMachine lost symbol 1"

"$CLI" --journal "$TMP/none.wal" --dump-orders > "$TMP/none.log" 2>&1 && fail "a missing journal is a success"
"$MACHINE" --journal "$TMP/none.wal" >> "$TMP/none.log" 2>&1 && fail "TimeMachine: a missing journal is a success"
[ ! -e "$TMP/none.wal" ] || fail "a missing journal was created"

echo "PASS: the tools show every order, and say so when they cannot"
