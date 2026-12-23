#!/bin/sh
# The replication flags on the real binary: each unsafe or half-given set
# refuses to boot and says why, before a journal is opened; a good set starts a
# primary that says so on /replication (docs/Runbook.md §10).
#
# WHY. ConfigValidationTest checks the rules; this checks that OrderEngine asks
# them, with every way in (flag, environment, config file). A primary that
# ignored a bad --replicate-listen would run for months with no standby.
#
# Usage: engine_replication_flags.sh <path-to-OrderEngine>

set -u

unset OB_NODE_ROLE OB_CLUSTER_ID OB_NODE_ID OB_REPLICATE_LISTEN OB_STANDBY_OF OB_PEERS OB_JOURNAL_ONLY \
      OB_REPLICATE_ALLOW_PLAINTEXT OB_JOURNAL_PATH OB_CONFIG_PATH OB_ADMIN_NO_AUTH OB_NO_JOURNAL
export OB_NO_PARTICIPANT_AUTH=1 OB_GATEWAY_PORT=0 OB_NO_PRICE_BAND=1 OB_NO_RISK_LIMITS=1
export OB_ADMIN_TOKEN=test-token-of-this-run

ENGINE="$1"
TMP="${TMPDIR:-/tmp}/ob_repl_flags_$$"
mkdir -p "$TMP" || exit 1
PID=""
cleanup() { [ -n "$PID" ] && kill -9 "$PID" 2>/dev/null; rm -rf "$TMP"; }
trap cleanup EXIT INT TERM
fails=0
note_fail() { echo "FAIL: $*"; fails=$((fails + 1)); }
J="$TMP/journal.wal"

# $1 what the refusal must say, rest: "env" arguments, the engine and its flags.
refuses() {
    why="$1"; shift
    env "$@" --symbols 1 --port 0 > "$TMP/log" 2>&1 &
    PID=$!
    waited=0
    while kill -0 "$PID" 2>/dev/null && [ "$waited" -lt 120 ]; do sleep 0.25; waited=$((waited + 1)); done
    if kill -0 "$PID" 2>/dev/null; then
        kill -9 "$PID"; wait "$PID" 2>/dev/null; PID=""
        note_fail "started with: $*"; return
    fi
    wait "$PID"; rc=$?; PID=""
    if [ "$rc" -ne 1 ] || ! grep -q "\[Replication\] FATAL: refusing to start" "$TMP/log" ||
       ! grep -q -e "$why" "$TMP/log"; then
        note_fail "exit $rc, without '$why': $*"; tail -5 "$TMP/log"; return
    fi
    [ ! -e "$J" ] || note_fail "the journal was opened before the refusal: $*"
    echo "  ok  refused: $why"
}

IDS="--cluster-id c1 --node-id n1"
# shellcheck disable=SC2086
{
refuses "--cluster-id"                 "$ENGINE" --journal "$J" --node-id n1 --replicate-listen 127.0.0.1:0
refuses "--node-id"                    "$ENGINE" --journal "$J" --cluster-id c1 --replicate-listen 127.0.0.1:0
refuses "--replicate-allow-plaintext"  "$ENGINE" --journal "$J" $IDS --replicate-listen 0.0.0.0:0
refuses "--replicate-allow-plaintext"  OB_STANDBY_OF=192.0.2.1:9100 "$ENGINE" --journal "$J" $IDS
refuses "IPV4:PORT"                    "$ENGINE" --journal "$J" $IDS --replicate-listen 9100
refuses "journal"                      OB_NO_JOURNAL=1 "$ENGINE" $IDS --replicate-listen 127.0.0.1:0
refuses "admin-no-auth"                OB_ADMIN_TOKEN= "$ENGINE" --admin-no-auth --journal "$J" $IDS --standby-of 127.0.0.1:9100
P="n2=127.0.0.1:30401,n3=127.0.0.1:30402"
refuses "exclude each other"           "$ENGINE" --journal "$J" $IDS --replicate-listen 127.0.0.1:0 --peers $P --standby-of 127.0.0.1:9100
refuses "needs --replicate-listen"     OB_PEERS=$P "$ENGINE" --journal "$J" $IDS
refuses "an even number"               "$ENGINE" --journal "$J" $IDS --replicate-listen 127.0.0.1:0 --peers n2=127.0.0.1:30401
refuses "--journal-only"               OB_JOURNAL_ONLY=1 "$ENGINE" --journal "$J" $IDS --replicate-listen 127.0.0.1:0
refuses "needs --report-store"         "$ENGINE" --journal "$J" $IDS --replicate-listen 127.0.0.1:0 --peers $P
refuses "a witness has no book"        "$ENGINE" --journal "$J" $IDS --replicate-listen 127.0.0.1:0 --peers $P --journal-only --report-store "$TMP/r.store"
printf 'cluster_id = c1\nnode_id = n1\nreplicate_listen = 0.0.0.0:0\n' > "$TMP/engine.conf"
refuses "--replicate-allow-plaintext"  "$ENGINE" --journal "$J" --config "$TMP/engine.conf"
}

# A primary, from the config file.
printf 'cluster_id = c1\nnode_id = n1\nreplicate_listen = 127.0.0.1:0\n' > "$TMP/engine.conf"
"$ENGINE" --symbols 1 --port 0 --journal "$J" --config "$TMP/engine.conf" > "$TMP/log" 2>&1 &
PID=$!
waited=0
while ! grep -q "Listening on http" "$TMP/log" && [ "$waited" -lt 120 ]; do sleep 0.25; waited=$((waited + 1)); done
ADMIN="$(sed -n 's|.*Listening on http://[^:]*:\([0-9]*\).*|\1|p' "$TMP/log" | head -1)"
VIEW="$(python3 -c "
import sys,urllib.request
r=urllib.request.Request('http://127.0.0.1:$ADMIN/replication',headers={'Authorization':'Bearer '+sys.argv[1]})
print(urllib.request.urlopen(r,timeout=5).read().decode())" "$OB_ADMIN_TOKEN" 2>&1)"
case "$VIEW" in
    *'"role":"primary"'*'"clusterId":"c1"'*'"nodeId":"n1"'*'"connected":false'*) echo "  ok  a primary with no standby yet" ;;
    *) note_fail "/replication: $VIEW"; tail -5 "$TMP/log" ;;
esac
grep -q "Primary: shipping the journal to a standby on 127.0.0.1:" "$TMP/log" || note_fail "the boot log does not say it ships"
kill -TERM "$PID"; wait "$PID"; rc=$?; PID=""
[ "$rc" -eq 0 ] || note_fail "a primary with no standby exits $rc on SIGTERM"

[ "$fails" -eq 0 ] || exit 1
echo "PASS: unsafe replication flags refuse to boot; a primary says it is one"
