#!/bin/sh
# The order port must not put credentials or orders on the network in plaintext
# unless the operator says so by name.
#
# WHAT WAS WRONG. --gateway-bind defaulted to 0.0.0.0 and the engine speaks no
# TLS, so every login frame (user and secret) and every order crossed whatever
# network reached the host in the clear — with participant auth on, which is the
# default. Nothing in the log said so.
#
# NOW. The port binds 127.0.0.1 unless told otherwise, and a non-loopback bind
# refuses to boot unless --gateway-allow-plaintext (OB_GATEWAY_ALLOW_PLAINTEXT=1)
# accepts the risk. TLS terminates in the sidecar in deploy/tls, in front of the
# loopback port (GatewayTlsSidecarTest runs it end to end).
#
# Each refusal is checked for WHY it exited, under a deadline, the way
# gateway_requires_credentials.sh does: a serving engine never exits.
#
# Usage: gateway_refuses_plaintext.sh <path-to-OrderEngine>

set -u

unset OB_PARTICIPANT_CREDENTIALS OB_NO_PARTICIPANT_AUTH OB_GATEWAY_PORT OB_GATEWAY_BIND \
      OB_GATEWAY_ALLOW_PLAINTEXT OB_ADMIN_TOKEN OB_ADMIN_NO_AUTH OB_ADMIN_BIND \
      OB_JOURNAL_PATH OB_CONFIG_PATH OB_NODE_ROLE
# Not what this test is about (engine_requires_controls.sh).
export OB_NO_PRICE_BAND=1 OB_NO_JOURNAL=1 OB_NO_RISK_LIMITS=1

ENGINE="$1"
TMP="${TMPDIR:-/tmp}/ob_gw_plaintext_$$"
mkdir -p "$TMP" || exit 1
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT INT TERM

# Synthetic secret; nothing here is a real credential.
printf 'test-firm:not-a-real-secret:100\n' > "$TMP/valid.conf"
chmod 600 "$TMP/valid.conf"
printf 'gateway_bind = 0.0.0.0\n' > "$TMP/wide.conf"
CREDS="--participant-credentials $TMP/valid.conf"

fails=0
note_fail() { echo "FAIL: $*"; fails=$((fails + 1)); }

# $1 log; the rest: "env" arguments, the engine, its flags. Sets $rc to the exit
# status, or "running" if it was still up at the deadline or once it listened.
run_engine() {
    log="$1"; shift
    : > "$log"
    env "$@" --admin-no-auth --port 0 --gateway-port 0 --threads 1 --symbols 1 > "$log" 2>&1 &
    pid=$!
    waited=0
    while [ "$waited" -lt 150 ]; do         # 150 x 0.2s = 30s: a sanitizer boot is slow
        grep -q "Order Gateway listening" "$log" 2>/dev/null && break
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.2
        waited=$((waited + 1))
    done
    if kill -0 "$pid" 2>/dev/null; then
        kill -9 "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        rc="running"
    else
        wait "$pid" 2>/dev/null
        rc=$?
    fi
}

# $1 label, the rest as run_engine
must_refuse() {
    label="$1"; shift
    log="$TMP/refuse.log"
    run_engine "$log" "$@"
    if [ "$rc" = "running" ]; then
        note_fail "$label: the engine STARTED — it put the order port on a non-loopback address in plaintext"
        cat "$log"
    elif [ "$rc" -eq 0 ]; then
        note_fail "$label: exited 0"; cat "$log"
    elif grep -q "Order Gateway listening" "$log"; then
        note_fail "$label: bound the order port before giving up"; cat "$log"
    elif ! grep -q "is not loopback" "$log" || ! grep -q -- "--gateway-allow-plaintext" "$log"; then
        note_fail "$label: exited $rc, but not because the bind is plaintext off loopback"; cat "$log"
    else
        echo "  ok  $label — refused, naming the opt-out"
    fi
}

# $1 label, $2 the address it must listen on, $3 1 if a plaintext warning is due; the rest as run_engine
must_start() {
    label="$1"; addr="$2"; warn="$3"; shift 3
    log="$TMP/start.log"
    run_engine "$log" "$@"
    if [ "$rc" != "running" ] || ! grep -q "Order Gateway listening on $addr:" "$log"; then
        note_fail "$label: did not listen on $addr (status $rc)"; cat "$log"
    elif [ "$warn" = 1 ] && ! grep -q "WARNING: the order port listens on $addr in plaintext" "$log"; then
        note_fail "$label: started without saying the order port is plaintext off loopback"; cat "$log"
    elif [ "$warn" = 0 ] && grep -q "in plaintext" "$log"; then
        note_fail "$label: warned about plaintext on loopback"; cat "$log"
    else
        echo "  ok  $label — listening on $addr"
    fi
}

# ── With credentials, every way of widening the bind refuses ────────────────
# shellcheck disable=SC2086
must_refuse "--gateway-bind 0.0.0.0"              "$ENGINE" $CREDS --gateway-bind 0.0.0.0
# shellcheck disable=SC2086
must_refuse "OB_GATEWAY_BIND=0.0.0.0"             OB_GATEWAY_BIND=0.0.0.0 "$ENGINE" $CREDS
# shellcheck disable=SC2086
must_refuse "gateway_bind = 0.0.0.0 in --config"  "$ENGINE" $CREDS --config "$TMP/wide.conf"
# shellcheck disable=SC2086
must_refuse "one interface's address"             "$ENGINE" $CREDS --gateway-bind 192.0.2.1
# Without credentials the orders still cross in the clear.
must_refuse "--no-participant-auth"               "$ENGINE" --no-participant-auth --gateway-bind 0.0.0.0
# The opt-out is a flag on its own: the env form takes 1/true, nothing else.
# shellcheck disable=SC2086
must_refuse "OB_GATEWAY_ALLOW_PLAINTEXT=0"        OB_GATEWAY_ALLOW_PLAINTEXT=0 "$ENGINE" $CREDS \
            --gateway-bind 0.0.0.0

# An address that is not IPv4 is refused before the journal replays, not at bind.
log="$TMP/refuse.log"
# shellcheck disable=SC2086
run_engine "$log" "$ENGINE" $CREDS --gateway-bind localhost
if [ "$rc" = "running" ] || [ "$rc" -eq 0 ] || ! grep -q "'localhost': not an IPv4 address" "$log"; then
    note_fail "--gateway-bind localhost: status $rc"; cat "$log"
else
    echo "  ok  --gateway-bind localhost — refused as not IPv4"
fi

# ── What must still start ───────────────────────────────────────────────────
# shellcheck disable=SC2086
must_start "default"                              127.0.0.1 0 "$ENGINE" $CREDS
# shellcheck disable=SC2086
must_start "--gateway-allow-plaintext"            0.0.0.0 1 "$ENGINE" $CREDS --gateway-bind 0.0.0.0 \
           --gateway-allow-plaintext
# shellcheck disable=SC2086
must_start "OB_GATEWAY_ALLOW_PLAINTEXT=1"         0.0.0.0 1 OB_GATEWAY_ALLOW_PLAINTEXT=1 \
           OB_GATEWAY_BIND=0.0.0.0 "$ENGINE" $CREDS

if [ "$fails" -ne 0 ]; then
    echo "FAIL: $fails case(s) failed"
    exit 1
fi
echo "PASS: the order port binds loopback by default and refuses plaintext off loopback unless --gateway-allow-plaintext"
exit 0
