#!/usr/bin/env bash
# Run the shipped docker-compose.yml end to end, as docs/Runbook.md §11
# "Docker" says to, and look at it from outside.
#
# WHY. Nothing ran compose: the image was built and booted by itself, and the
# sidecar's config was tested outside its container. What only the deployment
# decides (which ports the network can reach, who the sidecar runs as, whether
# that user can read the key) was checked by hand once.
#
# Certificates and credentials are generated here and removed at the end, with
# every container, network, volume and image this run made (project
# ob-compose-smoke). It refuses to start if the deployment's fixed container
# names are taken, so it cannot touch a running one.
#
# Needs docker compose, openssl, curl and python3; ports 9443 and 8443 free.
#
# Usage: scripts/compose_smoke.sh [--no-build]   (--no-build: reuse this project's images,
#                                                 and keep them)

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

BUILD=1
[ "${1:-}" = "--no-build" ] && BUILD=0

COMPOSE=(docker compose -p ob-compose-smoke -f docker-compose.yml)
CLIENT=(python3 scripts/compose_smoke_client.py)
LISTENER=ob-compose-smoke-itch-listener
LISTENER_IMAGE=python:3.12-alpine
ITCH_GROUP=239.1.1.1
ITCH_PORT=26400
ITCH_RETRANSMIT_PORT=26401
ITCH_REQUEST_PORT=26402
ITCH_SNAPSHOT_PORT=26403
SIDECAR_UID=10001
ENGINE_UID=10002

fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "  ok  $*"; }
# Logs are searched as `grep -q PATTERN <(...)`, never piped into it: grep -q
# leaves at the first match, the writer dies of the closed pipe, and pipefail
# then reads a match as none.

for name in orderengine-primary orderengine-tls orderengine-mdsub "$LISTENER"; do
    if docker container inspect "$name" >/dev/null 2>&1; then
        fail "a container named $name exists; this test will not touch it"
    fi
done

# Under HOME, not /tmp: Docker on macOS shares only some directories.
DIR="$(mktemp -d "$PWD/build-compose-smoke.XXXXXX")"
cleanup() {
    local rc=$?
    trap - EXIT
    if [ "$rc" -ne 0 ]; then "${COMPOSE[@]}" logs --no-color --tail 40 2>&1 || true; fi
    docker rm -f "$LISTENER" >/dev/null 2>&1 || true   # it holds the network
    local images=()
    [ "$BUILD" = 1 ] && images=(--rmi local)
    "${COMPOSE[@]}" down -v --remove-orphans ${images[@]+"${images[@]}"} >/dev/null 2>&1 \
        || echo "warning: docker compose down failed" >&2
    rm -rf "$DIR"
    exit "$rc"
}
trap cleanup EXIT

# ── Throwaway certificate and credentials ────────────────────────────────────
mkdir "$DIR/tls"
issue() {   # a server certificate for localhost, into $DIR/tls
    openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
        -keyout "$DIR/tls/server.key.new" -out "$DIR/server.csr" -subj "/CN=localhost"
    openssl x509 -req -in "$DIR/server.csr" -CA "$DIR/ca.crt" -CAkey "$DIR/ca.key" \
        -CAcreateserial -days 1 -extfile "$DIR/server.ext" -out "$DIR/tls/server.crt.new"
    chmod 600 "$DIR/tls/server.key.new"
    mv -f "$DIR/tls/server.key.new" "$DIR/tls/server.key"
    mv -f "$DIR/tls/server.crt.new" "$DIR/tls/server.crt"
}
# As the Runbook's `sudo chown`, without needing sudo here. It counts on Linux
# (CI): there a key left with its host owner stops the sidecar. Docker on macOS
# shows a bind mount's files as owned by whoever looks.
own_key() {
    docker run --rm --user 0 --entrypoint chown -v "$DIR/tls:/tls" \
        ob-compose-smoke-tls-sidecar "$1" /tls/server.key
}
{
    openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
        -keyout "$DIR/ca.key" -out "$DIR/ca.crt" -days 1 -subj "/CN=compose-smoke-ca" \
        -addext keyUsage=critical,keyCertSign,cRLSign
    printf '%s\n' subjectAltName=DNS:localhost extendedKeyUsage=serverAuth \
        authorityKeyIdentifier=keyid > "$DIR/server.ext"
    issue
} > "$DIR/openssl.log" 2>&1 || { cat "$DIR/openssl.log"; fail "openssl"; }
SECRET="$(openssl rand -hex 16)"
echo "smoke:$SECRET:100,101" > "$DIR/participants.cred"
chmod 600 "$DIR/participants.cred"
OB_ADMIN_TOKEN="$(openssl rand -hex 32)"
export OB_ADMIN_TOKEN
export OB_PARTICIPANT_CREDENTIALS_FILE="$DIR/participants.cred"
export OB_TLS_CERT_DIR="$DIR/tls"
unset OB_ADMIN_PUBLISH
# The shipped config with the ITCH feed on, as the Runbook says to turn it on.
{ cat config/engine.conf.example
  printf '%s\n' "itch_dest = $ITCH_GROUP:$ITCH_PORT" "itch_seq_file = /app/journal/itch.seq" \
      "itch_store = /app/journal/itch.store"
  # Off loopback, for this network's containers: its only subscribers are ours.
  printf '%s\n' "itch_retransmit_port = $ITCH_RETRANSMIT_PORT" "itch_retransmit_bind = 0.0.0.0" \
      "itch_request_port = $ITCH_REQUEST_PORT" "itch_request_bind = 0.0.0.0" \
      "itch_snapshot_port = $ITCH_SNAPSHOT_PORT" "itch_snapshot_bind = 0.0.0.0"
} > "$DIR/engine.conf"
export OB_ENGINE_CONFIG="$DIR/engine.conf"

# ── Up ───────────────────────────────────────────────────────────────────────
if [ "$BUILD" = 1 ]; then "${COMPOSE[@]}" build --quiet; fi
own_key "$SIDECAR_UID"
docker run --rm --user 0 --entrypoint chown -v "$DIR:/d" ob-compose-smoke-tls-sidecar \
    "$ENGINE_UID" /d/participants.cred
"${COMPOSE[@]}" up -d --no-build
for i in $(seq 60); do
    if "${CLIENT[@]}" open localhost 9443 >/dev/null 2>&1; then break; fi
    [ "$i" -lt 60 ] || fail "9443 never opened"
    sleep 1
done
ok "compose up: the engine is healthy and 9443 is open"

# A neighbour on the compose network, in the feed's multicast group from before
# the first order until the end.
NETWORK="$(docker inspect -f '{{range $k, $v := .NetworkSettings.Networks}}{{$k}}{{end}}' \
    orderengine-primary)"
docker run -d --name "$LISTENER" --network "$NETWORK" -v "$PWD/scripts:/s:ro" \
    "$LISTENER_IMAGE" python3 /s/compose_itch_listener.py "$ITCH_GROUP" "$ITCH_PORT" >/dev/null
heard() {   # heard PATTERN WHAT: a line of the listener's, within 30 s
    for _ in $(seq 30); do
        if grep -qE "$1" <(docker logs "$LISTENER" 2>&1); then return; fi
        sleep 1
    done
    docker logs "$LISTENER" 2>&1 | tail -20
    fail "the ITCH listener did not hear $2"
}
heard '^listening$' "anything: it never joined the group"

# ── Order entry: TLS on 9443, and nothing else ───────────────────────────────
"${CLIENT[@]}" trade localhost 9443 "$DIR/ca.crt" smoke "$SECRET" 100 101
# The market-data subscriber's container reads the engine's shared-memory ring:
# the resting sell must reach it as a level added.
for i in $(seq 30); do
    if grep -q "ADD ASK" <("${COMPOSE[@]}" logs --no-color md-subscriber 2>&1); then break; fi
    [ "$i" -lt 30 ] || fail "md-subscriber heard nothing of the order"
    sleep 1
done
ok "the market-data subscriber heard the order"
heard '^[0-9]+ A ' "the order"
ok "a neighbour in the multicast group heard the order on the ITCH feed"
"${CLIENT[@]}" closed localhost 9001
"${CLIENT[@]}" closed localhost 8080

# From another container, on the engine's own network: what a published port
# list does not hide.
inside() {   # inside PORT: "open" or "closed", as a neighbour sees engine-primary
    docker run --rm --network "$NETWORK" --entrypoint bash ob-compose-smoke-tls-sidecar -c \
        "(exec 3<>/dev/tcp/engine-primary/$1) 2>/dev/null && echo open || echo closed"
}
[ "$(inside 9443)" = open ]   || fail "a neighbour cannot reach 9443, so the probe shows nothing"
[ "$(inside 9001)" = closed ] || fail "a container on the network reaches the plaintext order port"
[ "$(inside 8080)" = closed ] || fail "a container on the network reaches the plaintext admin port"
ok "a neighbour on the compose network reaches 9443, not 9001 or 8080"

# ── Admin: TLS on 8443, on the host's loopback ───────────────────────────────
admin() { curl -s --max-time 10 --cacert "$DIR/ca.crt" "$@"; }
[ "$(admin -o /dev/null -w '%{http_code}' https://localhost:8443/metrics)" = 401 ] \
    || fail "/metrics without the token did not answer 401 over TLS"
admin -f -H "Authorization: Bearer $OB_ADMIN_TOKEN" https://localhost:8443/metrics > "$DIR/metrics" \
    || fail "/metrics with the token failed over TLS"
grep -q '"gatewayReportsWithheld":0' "$DIR/metrics" || fail "/metrics: $(cat "$DIR/metrics")"
if curl -s --max-time 10 http://localhost:8443/health >/dev/null 2>&1; then
    fail "plain HTTP was answered on 8443"
fi
[ "$(docker port orderengine-primary 8443/tcp)" = "127.0.0.1:8443" ] \
    || fail "8443 is published on $(docker port orderengine-primary 8443/tcp)"
[ -z "$(docker port orderengine-primary 8080/tcp 2>/dev/null)" ] || fail "8080 is published"
ok "admin answers over TLS on 127.0.0.1:8443 with the token, 401 without; no plain HTTP"

# ── The sidecar's user, and its key ──────────────────────────────────────────
[ "$("${COMPOSE[@]}" exec -T tls-sidecar id -u)" = "$SIDECAR_UID" ] \
    || fail "the sidecar runs as uid $("${COMPOSE[@]}" exec -T tls-sidecar id -u)"
ok "the sidecar runs as uid $SIDECAR_UID, with a 0600 key of that uid's"

# Rotation: a new key, SIGHUP, and the new certificate is served on both ports.
issue > "$DIR/openssl.log" 2>&1 || { cat "$DIR/openssl.log"; fail "openssl"; }
own_key "$SIDECAR_UID"
"${COMPOSE[@]}" kill -s HUP tls-sidecar >/dev/null 2>&1
served() {
    openssl s_client -connect "localhost:$1" -servername localhost </dev/null 2>/dev/null \
        | openssl x509 -noout -fingerprint -sha256 2>/dev/null || true
}
want="$(openssl x509 -in "$DIR/tls/server.crt" -noout -fingerprint -sha256)"
for port in 9443 8443; do
    for _ in $(seq 50); do [ "$(served "$port")" = "$want" ] && break; sleep 0.2; done
    [ "$(served "$port")" = "$want" ] || fail "$port still serves the old certificate after SIGHUP"
done
ok "SIGHUP serves a rotated certificate on 9443 and 8443"

# ── The engine's user, and a volume from an image that ran as root ───────────
[ "$("${COMPOSE[@]}" exec -T engine-primary id -u)" = "$ENGINE_UID" ] \
    || fail "the engine runs as uid $("${COMPOSE[@]}" exec -T engine-primary id -u)"
own_journal() {   # own_journal OWNER [FLAG]: the Runbook's one-time command
    "${COMPOSE[@]}" run --rm -T --no-deps --user 0 --entrypoint chown engine-primary \
        ${2:+"$2"} "$1:$1" /app/journal
}
refused() {   # refused WHAT PATTERN
    "${COMPOSE[@]}" up -d --no-build --no-deps engine-primary >/dev/null 2>&1
    for _ in $(seq 30); do
        if grep -q "$2" <("${COMPOSE[@]}" logs --no-color engine-primary 2>&1); then
            "${COMPOSE[@]}" stop engine-primary >/dev/null 2>&1
            ok "$1: refused, and says why"
            return
        fi
        sleep 1
    done
    fail "$1: the engine did not say '$2'"
}
"${COMPOSE[@]}" stop >/dev/null 2>&1
own_journal 0 -R
refused "a volume that belongs to root" "not writable by this process (uid $ENGINE_UID"
own_journal "$ENGINE_UID"   # the directory only
refused "a volume whose files still belong to root" "opening it for writing failed"
own_journal "$ENGINE_UID" -R
"${COMPOSE[@]}" up -d --no-build
"${CLIENT[@]}" trade localhost 9443 "$DIR/ca.crt" smoke "$SECRET" 100 101
ok "the engine runs as uid $ENGINE_UID, and trades on an old volume after the Runbook's chown"

# ── The ITCH feed over that stop and start ───────────────────────────────────
heard '^[0-9]+ S C$' "the end of messages at the stop"
heard '^[0-9]+ S O$' "the restarted feed's start of messages"
if docker logs "$LISTENER" 2>&1 | grep -E '^(GAP|AGAIN)'; then
    fail "the ITCH sequence did not continue over the restart"
fi
ok "the ITCH feed continued its sequence over a restart, with nothing lost or sent twice"

# ── Its recovery ports, from the same network ────────────────────────────────
sleep 2   # the last trade leaves within 10 ms of its answer; the listener prints it after
docker logs "$LISTENER" > "$DIR/heard" 2>&1
docker run --rm --network "$NETWORK" -v "$PWD/scripts:/s:ro" -v "$DIR/heard:/heard:ro" \
    "$LISTENER_IMAGE" python3 /s/compose_itch_recovery.py engine-primary \
    "$ITCH_RETRANSMIT_PORT" "$ITCH_REQUEST_PORT" "$ITCH_SNAPSHOT_PORT" /heard \
    || fail "the ITCH recovery ports"
echo "compose smoke passed"
