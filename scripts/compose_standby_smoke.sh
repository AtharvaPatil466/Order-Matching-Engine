#!/usr/bin/env bash
# Run docker-compose.yml's `standby` profile end to end (docs/Runbook.md §10,
# "With compose"): the seeded standby attaches through both mutual-TLS
# sidecars, the primary is stopped, the standby promoted over TLS, and an order
# trades on it.
#
# WHY. The certificates' names, the seed's copy and who can reach whom exist
# only in compose; scripts/standby_failover.sh uses neither TLS nor containers.
#
# Certificates and credentials are generated here and removed at the end, with
# every container, volume and image of this run (project ob-compose-standby).
#
# Needs docker compose, openssl, curl and python3; ports 9443, 8443, 9543 and
# 8543 free.  Usage: scripts/compose_standby_smoke.sh

set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

COMPOSE=(docker compose -p ob-compose-standby -f docker-compose.yml --profile standby)
fail() { echo "FAIL: $*" >&2; exit 1; }
ok()   { echo "  ok  $*"; }

for name in primary tls mdsub repl-primary standby-seed standby repl-standby tls-standby; do
    if docker container inspect "orderengine-$name" >/dev/null 2>&1; then
        fail "a container named orderengine-$name exists; this test will not touch it"
    fi
done

DIR="$(mktemp -d "$PWD/build-compose-standby.XXXXXX")"   # under HOME: Docker on macOS shares it
cleanup() {
    local rc=$?
    trap - EXIT
    if [ "$rc" -ne 0 ]; then "${COMPOSE[@]}" logs --no-color --tail 40 2>&1 || true; fi
    "${COMPOSE[@]}" down -v --remove-orphans --rmi local >/dev/null 2>&1 \
        || echo "warning: docker compose down failed" >&2
    rm -rf "$DIR"
    exit "$rc"
}
trap cleanup EXIT

EC=(-newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes)
ca() {   # ca NAME
    openssl req -x509 "${EC[@]}" -keyout "$DIR/$1.key" -out "$DIR/$1.crt" -days 1 -subj "/CN=$1" \
        -addext keyUsage=critical,keyCertSign,cRLSign
}
issue() {   # issue CA DNS-NAME OUT-WITHOUT-SUFFIX
    printf 'subjectAltName=DNS:%s\nextendedKeyUsage=serverAuth,clientAuth\nauthorityKeyIdentifier=keyid\n' \
        "$2" > "$DIR/ext"
    openssl req "${EC[@]}" -keyout "$3.key" -out "$DIR/csr" -subj "/CN=$2"
    openssl x509 -req -in "$DIR/csr" -CA "$DIR/$1.crt" -CAkey "$DIR/$1.key" -CAcreateserial \
        -days 1 -extfile "$DIR/ext" -out "$3.crt"
    chmod 600 "$3.key"
}
mkdir "$DIR/tls" "$DIR/node-a" "$DIR/node-b"
{
    ca public-ca; issue public-ca localhost "$DIR/tls/server"
    ca cluster-ca
    for node in node-a node-b; do
        issue cluster-ca "$node" "$DIR/$node/node"
        cp "$DIR/cluster-ca.crt" "$DIR/$node/"
    done
} > "$DIR/openssl.log" 2>&1 || { cat "$DIR/openssl.log"; fail "openssl"; }
SECRET="$(openssl rand -hex 16)"
echo "smoke:$SECRET:100,101" > "$DIR/participants.cred"
OB_ADMIN_TOKEN="$(openssl rand -hex 32)"
export OB_ADMIN_TOKEN OB_PARTICIPANT_CREDENTIALS_FILE="$DIR/participants.cred" OB_TLS_CERT_DIR="$DIR/tls"
export OB_REPL_CERT_DIR_A="$DIR/node-a" OB_REPL_CERT_DIR_B="$DIR/node-b"
export OB_CLUSTER_ID=smoke OB_NODE_ID=node-a OB_REPLICATE_LISTEN=127.0.0.1:9100
unset OB_ENGINE_CONFIG OB_ADMIN_PUBLISH OB_STANDBY_OF OB_STANDBY_REPLICATE_LISTEN

"${COMPOSE[@]}" build --quiet
# The keys to the sidecars' user, as the Runbook's `sudo chown`.
docker run --rm --user 0 --entrypoint chown -v "$DIR:/d" ob-compose-standby-tls-sidecar \
    10001 /d/tls/server.key /d/node-a/node.key /d/node-b/node.key
"${COMPOSE[@]}" up -d --no-build

admin() {   # admin PORT PATH [curl flags...]
    local port="$1" path="$2"; shift 2
    curl -s --max-time 40 --cacert "$DIR/public-ca.crt" -H "Authorization: Bearer $OB_ADMIN_TOKEN" \
        "$@" "https://localhost:$port$path"
}
await() {   # await WHAT PORT PATH PATTERN
    for _ in $(seq 60); do
        if grep -q "$4" <(admin "$2" "$3" 2>/dev/null); then ok "$1"; return; fi
        sleep 1
    done
    fail "$1: $(admin "$2" "$3" || true)"
}
trade() { python3 scripts/compose_smoke_client.py trade localhost "$1" "$DIR/public-ca.crt" smoke "$SECRET" 100 101; }
CAUGHT_UP='"role":"standby".*"connected":true.*"lagRecords":0'

await "the standby attached through both sidecars" 8543 /replication "$CAUGHT_UP"
trade 9443
# The books, not a lag of 0: that is measured from what the primary last told the
# standby, so it is 0 too while the trade is still on its way.
BOOK="$(admin 8443 '/book?symbolId=0')"
for _ in $(seq 30); do
    COPY="$(admin 8543 '/book?symbolId=0')"
    if [ "$COPY" = "$BOOK" ]; then break; fi
    sleep 1
done
[ "$COPY" = "$BOOK" ] || fail "the books differ: $BOOK on the primary, $COPY on the standby"
ok "and has the primary's trade"
[ "$(admin 8543 /promote -o /dev/null -w '%{http_code}' -d 'old primary is dead')" = 409 ] \
    || fail "promoted under a live primary"
ok "a promotion is refused while the primary is connected"

"${COMPOSE[@]}" stop engine-primary >/dev/null 2>&1
for _ in $(seq 30); do   # until the link has seen it go
    SAID="$(admin 8543 /promote -d 'old primary is dead')"
    case "$SAID" in *'"promoted":true'*) break ;; esac
    sleep 1
done
case "$SAID" in *'"promoted":true,"term":2'*) ok "promoted: $SAID" ;; *) fail "promotion: $SAID" ;; esac
await "the standby is ready" 8543 /readyz '"ready"'
trade 9543
echo "compose standby smoke passed"
