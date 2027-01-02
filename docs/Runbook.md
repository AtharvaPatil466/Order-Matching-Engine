# Operational Runbook

This runbook covers the one binary this repository builds and ships,
`OrderEngine` (`src/main.cpp`), which takes client orders on one TCP port in one
protocol. It describes what it does today, including what it does not do.

**Every `bash` block below is executed.** `scripts/runbook_smoke.sh` builds
`OrderEngine` and `JournalReplayCLI` in an `ubuntu:24.04` container, puts them on
`PATH`, and runs the blocks top to bottom in one shell, as an operator working
through this page would. A block preceded by a `runbook-smoke: skip` marker is
not run, and the marker says why (it needs systemd, Docker, a real NIC, or it
is a config file or sample output rather than a command). The script prints
every block it skips. It also fails if a flag listed in a table here is not in
`OrderEngine --help`. The `runbook-smoke` job in `.github/workflows/ci.yml` is
runs it on every push and pull request. The job was added in round 8 and first
ran, and passed, on that round's pull request.

---

## 1. What ships

| Binary | Takes client orders | Admin HTTP port | Journal | Market data |
|---|---|---|---|---|
| `OrderEngine` | Yes: a TCP port (default 9001) speaking the native binary protocol in `include/TcpGateway.h` (§8). Also the admin port's `/chaos/order`, off unless `OB_CHAOS_INJECT=1` and `OB_CHAOS_TOKEN` are set | Yes (default 8080) | Required (`--journal`) unless `--no-journal`, synced in groups (`--journal-sync`); the order port acks once its entry is on disk | Shared memory `orderbook_md`, read by `MdSubscriber orderbook_md`. ITCH 5.0 over MoldUDP64 with `--itch-dest` (§8, "ITCH market-data feed") |

`OrderEngine` runs a multi-threaded engine (`--threads`) over `--symbols`
symbols numbered from 0. FIX, OUCH, SBE, the DPDK path and the separate
`GatewayServer` binary were deleted (roadmap 1.2).

`OrderEngine` refuses an argument it does not understand, and a value flag with
nothing after it, before doing anything else:

<!-- runbook-smoke: skip — sample output, not a command -->
```text
[Config] FATAL: unknown argument '--lean' — refusing to start. See --help.
[Config] FATAL: --journal needs a value — refusing to start. See --help.
```

`--help` prints every flag it accepts, generated from the same table the check
uses. A flag always wins over its environment variable.

`OrderEngine` writes progress lines to stdout, flushed as they are written, and
FATAL lines to stderr. The commands below still run it under `stdbuf -oL`
(coreutils), which this build no longer needs.

The commands below assume the binaries are on `PATH`. A CMake build puts
`OrderEngine` and `MdSubscriber` in the build directory and
`JournalReplayCLI` in its `tools/` subdirectory.

---

## 2. Before the first start

### Journal storage

Put the journal on local storage: instance-store NVMe, a local SSD, or tmpfs if
losing it on a host reboot is acceptable. A network block device (EBS,
Persistent Disk, a SAN) puts a network round trip into every journal sync. On
AWS Nitro both instance-store and EBS volumes appear as `/dev/nvme*`; the
device model string tells them apart. This check prints what backs the journal
directory and exits non-zero on a network filesystem or an EBS volume:

```bash
JOURNAL_DIR=/var/lib/orderengine
mkdir -p "$JOURNAL_DIR"
SRC=$(findmnt -no SOURCE --target "$JOURNAL_DIR")
FSTYPE=$(findmnt -no FSTYPE --target "$JOURNAL_DIR")
echo "journal dir $JOURNAL_DIR: source=$SRC fstype=$FSTYPE"
case "$FSTYPE" in
  nfs*|cifs|9p) echo "FATAL: network filesystem ($FSTYPE)"; exit 1 ;;
  tmpfs|ramfs)  echo "WARN: RAM-backed, lost on host reboot" ;;
  *)
    DISK=$(lsblk -no PKNAME "$SRC" 2>/dev/null || true)
    MODEL=$(cat "/sys/block/${DISK:-none}/device/model" 2>/dev/null || true)
    case "$MODEL" in
      *"Elastic Block Store"*) echo "FATAL: EBS volume"; exit 1 ;;
      *"Instance Storage"*)    echo "OK: instance-store NVMe" ;;
      *) echo "WARN: device '${MODEL:-unknown}' not classified; confirm it is local by hand" ;;
    esac ;;
esac
```

### Upgrading onto an existing journal

Builds before `cdd45ac` seeded up to 200 synthetic Limit orders
per symbol, as participants 1 and 2, at startup, and journaled them. A journal
whose lineage began with such a build carries content epoch 0 in its header;
journals this build creates carry 1, and a checkpoint keeps the epoch of the
journal it was taken from. `OrderEngine` refuses to replay an epoch-0 journal
that holds entries:

<!-- runbook-smoke: skip — sample output, not a command -->
```text
[Engine] FATAL: <path> may hold orders nobody sent
        (journal content epoch 0; this build writes 1). ...
```

| Situation | Action |
|---|---|
| The node never took client traffic | Move the journal aside and start fresh |
| It holds real client orders too | Inspect it (`JournalReplayCLI --journal <copy> --tail 1000` shows each entry's participant), then start with `--replay-legacy-journal` (`OB_REPLAY_LEGACY_JOURNAL=1`) and cancel the participant 1 and 2 orders by id |

Once replayed, synthetic and real orders cannot be told apart, and the journal
stays epoch 0 through every checkpoint, so that node needs the flag on every
boot from then on.

### Upgrading across journal format v4

Format v4 gives every record a term and a log index that keep their value
across checkpoints and restarts. Its records are longer, so an older file is
not changed in place:

| Moment | The file | Going back to a build that writes v3 |
|---|---|---|
| Before the upgrade | v3 | |
| First boot of the new build | Read, replayed and appended to as v3. Boot prints `[Engine] NOTE: this journal is in format v3` | Possible: the older build reads everything in it. Leave `<journal>.term` where it is |
| First checkpoint: **every clean stop makes one**, and so does reaching 250,000 entries or 64 MiB, or `--journal-max-mb` | Rewritten whole as v4 | **Not possible.** The older build refuses the file (`was written in journal format v4`) and leaves it as it was |

There is no converter from v4 back to v3. To keep a way back, stop the old build
and copy its journal before the first boot of the new one; a node that then goes
back to the copy **loses every order acknowledged since**. A rehearsal that must
stay reversible has to end the new build with `kill -9`, not SIGTERM, before any
checkpoint.

The new build also creates `<journal>.term` (§7, "The term file").

### Upgrading across a change in the order rules

Replay re-runs each journaled order through this build's book rules, not the
rules of the build that admitted it. An order this build refuses is refused
again at replay (the replay count, §7, still counts it). Since roadmap 1.6-F2
and 1.6-F6 that is:

- a `Stop`, `StopLimit` or `MIT` with `stopPrice` 0, and a `StopLimit` with
  `stopLimitPrice` 0;
- a `TrailingStop` whose trail is not inside (0, reference);
- with a config file, an order priced outside its symbol's price band (§6),
  which older builds never applied.

An auction in the history can replay differently if it cancelled an order for
its minimum quantity and one participant then traded with itself in it: that
pair is now resolved by its self-trade rule instead.

A history with stops, MITs, trailing stops or pegs in it can also replay to
different trades: a `Stop` now elects a market order, elections test the
sweep's low and high print, and they run after the triggering order is final
([MatchingRules.md](MatchingRules.md) §5-6). To carry the book across rather
than re-run its history, stop the old `OrderEngine` with `SIGTERM`, which
checkpoints (§5), so the new build restores the resting orders instead of
replaying the trades. The
restore puts each order back as it rested, without judging it again under the
new rules; one the new build cannot hold at all (a price outside its band, a
smaller order pool) stops the boot (§5).

---

## 3. Starting OrderEngine

`OrderEngine` refuses to start without each control below, unless that one is
waived by name. Each waiver is a deliberate choice that shows in the log.

| Control | Set by | Waiver |
|---|---|---|
| Admin token | `--admin-token` / `OB_ADMIN_TOKEN` | `--admin-no-auth` |
| Order-port credentials (§8) | `--participant-credentials` | `--no-participant-auth` |
| An order port on loopback, with TLS in a sidecar (§8) | `--gateway-bind` (default `127.0.0.1`) | `--gateway-allow-plaintext`: logins and orders cross the network unencrypted |
| Journal (§7) | `--journal` / `OB_JOURNAL_PATH` | `--no-journal`: every acked order is lost on restart |
| A price band for every symbol | `instrument.<s>.min_price` / `max_price` (§6) | `--no-price-band`: a symbol without one centres its band on its first rest |
| A position limit for every participant the order port serves | `participants`, `participant.<id>.position_limit` (§6) | `--no-risk-limits`: a participant without one is unlimited |

With credentials, every participant id they name needs a limit. Without them
(`--no-participant-auth`) any id can trade, so `participants` must still be set
but only the ids it lists are limited.

```bash
mkdir -p /var/lib/orderengine /etc/orderengine
install -m 600 /dev/null /etc/orderengine/participants.conf
echo 'firm-a:replace-with-a-secret:100,101' > /etc/orderengine/participants.conf
cat > /etc/orderengine/engine.conf <<'CONF'
instrument.0.min_price = 90000
instrument.0.max_price = 110000
instrument.1.min_price = 90000
instrument.1.max_price = 110000
participants = 100,101
participant.100.position_limit = 1000000
participant.101.position_limit = 1000000
CONF
export OB_ADMIN_TOKEN=replace-with-a-long-random-secret
export OB_PARTICIPANT_CREDENTIALS=/etc/orderengine/participants.conf
stdbuf -oL OrderEngine --threads 2 --symbols 2 --port 8080 \
    --config /etc/orderengine/engine.conf \
    --journal /var/lib/orderengine/journal.wal \
    > /var/lib/orderengine/engine.log 2>&1 &
echo $! > /var/lib/orderengine/engine.pid
# The admin port opens only after the journal is replayed; retry until it answers.
curl -sf --retry 50 --retry-delay 1 --retry-connrefused http://127.0.0.1:8080/readyz
grep -F "[Engine] Ready for traffic." /var/lib/orderengine/engine.log
grep -F "Order Gateway listening on 127.0.0.1:9001" /var/lib/orderengine/engine.log
```

### Flags

| Flag | Environment | Default | Meaning |
|---|---|---|---|
| `--threads N` | — | 4 | Worker threads |
| `--symbols S` | — | 4 | Symbols 0..S-1 |
| `--port P` | — | 8080 | Admin HTTP port |
| `--admin-bind ADDR` | `OB_ADMIN_BIND` | 127.0.0.1 | Admin listen address (IPv4). The port is plain HTTP |
| `--admin-token TOKEN` | `OB_ADMIN_TOKEN` | — | Bearer token for every endpoint except `/health` and `/readyz` |
| `--admin-no-auth` | `OB_ADMIN_NO_AUTH=1` | off | Run the admin port without a token, on purpose |
| `--gateway-port P` | `OB_GATEWAY_PORT` | 9001 | Order-entry port (§8); 0 picks a free one. Also `gateway_port` in the config file |
| `--gateway-bind ADDR` | `OB_GATEWAY_BIND` | 127.0.0.1 | Order-entry listen address (IPv4). Also `gateway_bind`. Off loopback needs `--gateway-allow-plaintext` |
| `--gateway-allow-plaintext` | `OB_GATEWAY_ALLOW_PLAINTEXT=1` | off | Let `--gateway-bind` leave loopback: logins and orders cross the network unencrypted, on purpose (§8) |
| `--participant-credentials FILE` | `OB_PARTICIPANT_CREDENTIALS` | — | Order-port credentials, one per line as `user:secret:id[,id...]` (§8). Also `participant_credentials` |
| `--no-participant-auth` | `OB_NO_PARTICIPANT_AUTH=1` | off | Accept every claimed participant id on the order port, on purpose |
| `--config PATH` | `OB_CONFIG_PATH` | — | Config file (§6); one that cannot be read, or has a line that is not `key = value`, is fatal |
| `--journal PATH` | `OB_JOURNAL_PATH` | — | Journal file; replayed at boot (§7) |
| `--no-journal` | `OB_NO_JOURNAL=1` | off | Run with no journal, on purpose |
| `--no-price-band` | `OB_NO_PRICE_BAND=1` | off | Let a symbol with no configured band centre it on its first rest, on purpose |
| `--no-risk-limits` | `OB_NO_RISK_LIMITS=1` | off | Serve participants that have no position limit, on purpose |
| `--journal-max-mb MB` | `OB_JOURNAL_MAX_SIZE_MB` | off | Checkpoint once the journal reaches MB megabytes |
| `--journal-sync group\|immediate` | `OB_JOURNAL_SYNC` | group | `group`: a worker syncs at the end of a request, or of a run of requests queued behind one another, which share the sync. `immediate`: a sync inside every append. Either way the order port answers a request once its entry is synced (§8, "What it costs"). Also `journal_sync` |
| `--replay-legacy-journal` | `OB_REPLAY_LEGACY_JOURNAL=1` | off | Replay an epoch-0 journal (§2) |
| `--session-schedule PRE,OPEN,CLOSE_AUCTION,CLOSE` | `OB_SESSION_SCHEDULE` | off | Session timetable, HH:MM UTC. Without it `MOC`, `LOC` and a `DAY` order with no expiry are refused |
| `--itch-dest IPV4:PORT` | `OB_ITCH_DEST` | off | Publish ITCH over MoldUDP64 to this address (§8, "ITCH market-data feed"). Also `itch_dest` |
| `--itch-dest-b IPV4:PORT` | `OB_ITCH_DEST_B` | off | A second copy of the feed (§8, "Two lines"). Also `itch_dest_b` |
| `--itch-interface ADDR`, `--itch-interface-b ADDR` | `OB_ITCH_INTERFACE`, `OB_ITCH_INTERFACE_B` | routed | The address each line's multicast leaves by. Also `itch_interface`, `itch_interface_b` |
| `--itch-session S` | `OB_ITCH_SESSION` | OBENGINE | MoldUDP64 session. Also `itch_session` |
| `--itch-seq-file PATH` | `OB_ITCH_SEQ_FILE` | — | The feed's sequence, kept across restarts; required with a journal. Also `itch_seq_file` |
| `--itch-retransmit-port P` | `OB_ITCH_RETRANSMIT_PORT` | 0 | SoupBinTCP retransmission port; 0 runs none. Also `itch_retransmit_port` |
| `--itch-retransmit-bind ADDR` | `OB_ITCH_RETRANSMIT_BIND` | 127.0.0.1 | Retransmission listen address (IPv4). Also `itch_retransmit_bind` |
| `--itch-ttl N` | `OB_ITCH_TTL` | 1 | Multicast TTL. Also `itch_ttl` |
| `--itch-store PATH` | `OB_ITCH_STORE` | — | Every message the feed sends, on disk, so re-requests reach back across restarts; needs `--itch-seq-file`. Also `itch_store` |
| `--itch-request-port P` | `OB_ITCH_REQUEST_PORT` | 0 | UDP MoldUDP64 re-request port; 0 runs none. Also `itch_request_port` |
| `--itch-request-bind ADDR` | `OB_ITCH_REQUEST_BIND` | 127.0.0.1 | Re-request listen address (IPv4). Also `itch_request_bind` |
| `--itch-snapshot-port P` | `OB_ITCH_SNAPSHOT_PORT` | 0 | SoupBinTCP book snapshots for late joiners; 0 runs none. Also `itch_snapshot_port` |
| `--itch-snapshot-bind ADDR` | `OB_ITCH_SNAPSHOT_BIND` | 127.0.0.1 | Snapshot listen address (IPv4). Also `itch_snapshot_bind` |
| `--itch-heartbeat-ms MS` | `OB_ITCH_HEARTBEAT_MS` | 1000 | Heartbeat after this long with nothing sent, 0 to 60000; 0 sends none. Also `itch_heartbeat_ms` |
| `--report-store PATH` | `OB_REPORT_STORE` | off | Every execution report, numbered per participant, so a session that comes back (after a disconnect or a restart) resumes from it, and drop copies (§8, "Report streams"). Also `report_store` |
| `--cluster-id S` | `OB_CLUSTER_ID` | — | The replicating pair's name, the same on both nodes; required with replication (§10). Also `cluster_id` |
| `--node-id S` | `OB_NODE_ID` | — | This node's name in the pair; required with replication. Also `node_id` |
| `--replicate-listen IPV4:PORT` | `OB_REPLICATE_LISTEN` | off | Ship the journal to a standby that connects here (§10); port 0 picks a free one. Also `replicate_listen` |
| `--standby-of IPV4:PORT` | `OB_STANDBY_OF` | off | Run as the standby of the primary shipping there: no order port until `POST /promote` (§10). Also `standby_of` |
| `--peers ID=IPV4:PORT,...` | `OB_PEERS` | off | Run as a node of a quorum with these others (§10): an order is acknowledged once two of three disks have it. Needs `--replicate-listen` and, but on a witness, `--report-store`; excludes `--standby-of`. Also `peers` |
| `--journal-only` | `OB_JOURNAL_ONLY=1` | off | With `--peers`: a witness, which votes and keeps the journal, has no books and never trades; promoted, it only hands its records to an engine (§10) |
| `--replicate-allow-plaintext` | `OB_REPLICATE_ALLOW_PLAINTEXT=1` | off | Let any of these addresses leave loopback: every order crosses the network unencrypted and unauthenticated, on purpose |
| `--role ROLE` | `OB_NODE_ROLE` | — | Removed; any value refuses to boot (§10) |
| `--help` | — | — | Print the flags and exit |

Other environment variables `OrderEngine` reads: `OB_CHAOS_INJECT` and
`OB_CHAOS_TOKEN` (arm `/chaos/order`, §4) and every config key as `OB_<KEY>` (§6).

### What happens at boot, in order

1. Arguments are checked; an unknown one is fatal.
2. The config file is loaded, if one is named. A file that cannot be read, or
   that has a line that is not `key = value` (named on stderr), prints
   `[Config] FATAL: could not load` and exits 1. Nothing is loaded around a bad
   line.
3. Startup validation: every symbol's band and every listed participant's
   limit (§6), the journal (one is required unless `--no-journal`; its parent
   directory must be writable), and a node role (§10). Any failure
   prints `[Config] FATAL: startup configuration is invalid` with one line per
   problem, each naming its waiver where there is one, and exits 1.
   Then the order port's settings: a gateway port that is not a number is
   fatal, so is a `--gateway-bind` that is not IPv4 or is off loopback without
   `--gateway-allow-plaintext` (`[Gateway] FATAL: refusing to start`), and so
   are no credentials without `--no-participant-auth`, an
   unreadable credentials file and one that holds none (`[Auth] FATAL`), and a
   credentialed participant id with no position limit unless `--no-risk-limits`.
   Then the replication flags (§10): `[Replication] FATAL: refusing to start`.
   Then the ITCH flags (§8, "ITCH market-data feed"): a bad value, or an
   `--itch-*` option without `--itch-dest`, prints `[ITCH] FATAL: refusing to
   start` with one line per problem, naming the flag, and exits 1.
4. Each symbol's price band is set from `instrument.<s>.min_price` /
   `max_price` (§6), before any order exists, and each listed participant's
   position limit: `[Config] Price bands set for <B> of <S> symbols` and
   `[Risk] Position limits set for <N> participant(s)`. Under `--no-price-band`
   a symbol with no band centres it on its first resting order. The default
   rate limit is applied if `rate_limit.default_rate` and `default_burst` are
   set (`[Config] Rate limit: ...`).
5. The journal is opened, a torn final write is cut, and the journal is
   replayed (§7). The legacy-epoch and unreadable-journal refusals happen here,
   and so does `replay_entry_refused`: any entry replay cannot apply stops the
   boot.
6. The alert webhook is set up if `alert_webhook_url` is set (§6). An
   `https://` URL is refused: the dispatcher has no TLS client, so point it at
   a local TLS terminator on `http://127.0.0.1`. The session schedule, if one
   is given, is parsed; a malformed one is fatal.
7. The market-data segment `/orderbook_md` opens (a failure is a
   `[MarketData] WARNING` and no feed). With `--itch-dest`, the ITCH feed
   starts and publishes the replayed books as its start of day
   (`[ITCH] Publishing ITCH 5.0 over MoldUDP64 to ...`); a sequence file it
   cannot read, a port it cannot bind or a book it cannot encode prints
   `[ITCH] FATAL: ... refusing to start` and exits 1. Execution reports are
   switched on; both feeds are published from the order port's thread, behind
   them, once the journal entry behind each update is synced. Then the worker threads, the
   GTD/DAY expiry timer and, with `--session-schedule`, the session scheduler
   start.
8. The admin port binds. No token and no `--admin-no-auth` is fatal, and so
   is a failed bind.
9. The order port binds: `[Gateway] Order Gateway listening on ADDR:PORT`. A
   failed bind is fatal.
10. `[Engine] Ready for traffic.` `/readyz` answers 200 from here on.

With `--replicate-listen` the replication port opens just before step 8, once
the journal has its term. With `--standby-of` or `--peers` steps 7 and 9 wait for
a promotion (§10): `/readyz` answers 503 `{"status":"standby"}` until then.

Because the admin port opens only at step 8, and the order port at step 9,
a probe during replay gets
connection refused rather than 503. Give a liveness probe enough initial delay
for your replay time.

---

## 4. Health and monitoring

| Endpoint | Auth | Returns |
|---|---|---|
| `GET /health` | none | `{"status":"ok"}` |
| `GET /readyz` | none | 200 `{"status":"ready"}`, or 503 before the engine is ready, once its journal has halted (`journal_halted`, §7), on a standby or replica (`{"status":"standby"}`), and in a quorum on a primary that has none (`no_quorum`) or was replaced (`deposed`) and on a witness that leads (`witness_leads_nobody_trades`) (§10) |
| `GET /metrics` | token | JSON: `submitted`, `processed`, `rateLimited`, `backpressureRejected`, `queueDropped`, `pendingOrders`, the order port's `gatewayReportsDropped`, `gatewayReportsWithheld`, `gatewayReportsUndelivered`, `gatewaySnapshotsQueued`, `gatewayBooksAwaitingResync`, the report streams' counters (§8, "Report streams"), with `--itch-dest` the ITCH feed's counters (§8), and `e2eLatency` percentiles in ns |
| `GET /prometheus` | token | Text exposition of the metrics registry, then every counter `/metrics` lists by name (the order port's and the ITCH feed's), untyped, under the same name |
| `GET /book?symbolId=N` | token | 10 levels per side and the last trade; 503 `journal_halted` while the journal is halted (§7) |
| `GET /auction?symbolId=N` | token | Trading state and indicative auction price, paired and imbalance quantity; 503 while halted |
| `GET /audit?symbolId=N` | token | Best bid/ask, spread, 5 levels; 503 while halted |
| `GET /otr?participantId=N` | token | Order and trade counts and order-to-trade ratio, **symbol 0 only** |
| `GET /journal/head` | token | Whether a journal is on and its sequence number |
| `GET /version` | token | Git SHA and build time |
| `GET /replication` | token | This node's role, term, configuration hash, peer, last shipped and acknowledged record, lag and last refusal (§10); `{"role":"none"}` on a node that does not replicate |
| `POST /promote` | token | Makes a standby or a replica the primary (§10) |
| `GET /controls` | token | What an operator has halted and who is blocked: `{"allHalted":false,"haltedSymbols":[],"blockedParticipants":[]}` |
| `POST /controls?...` | token | Halts or resumes trading, blocks or unblocks a participant (below, "Stopping trading by hand"). Every endpoint but the two `POST`s is `GET` only |
| `GET /chaos/order?...` | token + `X-Chaos-Token` | Submits an order. `{"enabled":false}` unless `OB_CHAOS_INJECT=1` and `OB_CHAOS_TOKEN` are set |

`/book`, `/audit`, `/auction` and `/otr` take the lock of the book they read, so
each waits for the request that book's worker is running, and for no request
queued behind it: the worker lets a waiting read in before its next one, and
between two cancels of a kill switch. Under `--journal-sync immediate` that
request holds the lock across its disk sync, so a read of a busy book takes about
one sync; an expiry sweep there syncs once per order it expires before a read
gets in. The admin port serves one request at a time and lets 16 more wait; past
that it answers 503 `{"error":"busy"}`. `/health` and `/readyz` wait for none of
them, so neither says that a worker is stuck: the `STALLED` alert does (below).
A read of a book whose worker is stuck inside a request, or inside that sync,
is given up after 5 seconds: 503 `{"error":"book_busy"}`. Until the worker is back,
every later read of that book gets the same answer at once. `/otr` reads symbol 0.
Each read costs a busy worker the time it takes to
wake the admin thread: poll these views, do not loop on them. A read that was
waiting when the journal halted answers 503 like any later one.

A request has 2 seconds to arrive, all of it; then its connection is closed.
Requests are taken in one after another, before the token is looked at, so whoever
can open connections to the port again and again can still delay the probes and
`/controls`: that is one more reason to keep it on loopback or behind a filter.

Any other path returns the endpoint list. The token goes in an
`Authorization: Bearer <token>` header; without it every endpoint but `/health`
and `/readyz` answers 401.

```bash
curl -sf http://127.0.0.1:8080/health
H="Authorization: Bearer $OB_ADMIN_TOKEN"
curl -sf -H "$H" http://127.0.0.1:8080/metrics
curl -sf -H "$H" http://127.0.0.1:8080/prometheus
curl -sf -H "$H" "http://127.0.0.1:8080/book?symbolId=0"
curl -sf -H "$H" http://127.0.0.1:8080/journal/head
test "$(curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:8080/metrics)" = 401
```

Prometheus series `OrderEngine` can export (each appears once it is first
used): `orders_accepted_total`, `orders_rejected_total`,
`journal_entries_committed_total`, `order_pool_utilization_percent{symbol="N"}`.
`pendingOrders` and the latency percentiles are in `/metrics` JSON only. The
order port adds `gateway_connections_total` and `gateway_disconnects_total`.

<!-- runbook-smoke: skip — Prometheus configuration, not a command -->
```yaml
scrape_configs:
  - job_name: orderengine
    metrics_path: /prometheus
    authorization:
      credentials: <admin token>
    static_configs:
      - targets: ['localhost:8080']
```

### Alerts it sends

With `alert_webhook_url` set (§6) the engine posts each of these once, when it
starts, and again only after it was over:

| Source | Level | When |
|---|---|---|
| `Journal` | fatal | The journal halted: no order is taken until a restart (§7). Or its file was removed or replaced, seen within a second: the next order halts it (§7, "Write failures"). A standby, replica or witness halts at once (§10) |
| `ReportStore` | fatal | The report store failed: the same (§8). A removed or replaced file is seen within a second |
| `Replication` | fatal | On a standby or replica: it has had no primary for 10 s, so perhaps nobody trades. On the primary of a pair: another node was promoted, stop this one (§10) |
| `Standby` | critical | On a primary: a standby or peer has been away for 10 s. Sent again when a second peer goes |
| `Disk` | critical | A disk it writes to is nearly full (§7) |
| `MarketData` | critical | The ITCH feed halted, or its store stopped (§8) |
| `Worker`, `ReportStore`, `Checkpoint` | critical | `STALLED: ...`: it has got no further for a minute (§5, "Something is stuck") |
| `capacity_monitor` | warning | A worker's queue is nearly full |
| `kill_switch` | warning to fatal | A halt or a block, by an operator (below) |

A witness reports its journal and disk only. A node whose host dies sends
nothing: its peers do, and something outside must watch `/health` as well,
because the webhook is not retried and an engine that hangs cannot call it.

### Stopping trading by hand

One request changes one thing:

| `POST /controls` | Effect |
|---|---|
| `?block=PARTICIPANT` | Cancels every resting order of the participant and refuses each new order and replace it sends, `kill switch active`. It stays logged in, hears its cancels, and may still cancel |
| `?halt=SYMBOL` | Halts that book: no matching, no new orders. Cancels go through |
| `?halt=all` | Halts every book |
| `?unblock=PARTICIPANT`, `?resume=SYMBOL`, `?resume=all` | Releases that one. `?resume=all` ends the halt of all books only: a symbol halted by itself stays halted, a blocked participant blocked. Cancelled orders do not come back |

```bash
H="Authorization: Bearer $OB_ADMIN_TOKEN"
curl -sf -X POST -H "$H" "http://127.0.0.1:8080/controls?block=7"
curl -sf -X POST -H "$H" "http://127.0.0.1:8080/controls?halt=all"
curl -sf -X POST -H "$H" "http://127.0.0.1:8080/controls?resume=all"
curl -sf -H "$H" http://127.0.0.1:8080/controls | grep '"blockedParticipants":\[7\]'
curl -sf -X POST -H "$H" "http://127.0.0.1:8080/controls?unblock=7"
```

- The answer 200, the state as `GET /controls` shows it, comes once the change is
  made on every book, journaled and synced on this node. A restart keeps it, and so does a standby
  that has its records. Nothing but these requests releases it: alert on
  `controlsAllHalted`, `controlsHaltedSymbols` and `controlsBlockedParticipants`
  (`/metrics`, `/prometheus`).
- **Only 200 means done.** A change that has not finished in 5 seconds, most
  likely behind a stuck worker or disk (§5), is answered 202. `curl -f` takes that
  for a success, so look at the body:
  `{"pending":"block 7","unsweptWorkers":[0],"controls":{...}}`. What a
  block or a halt refuses is refused by then, but the workers it names have not
  cancelled, and a restart may not have the change. Every other worker has
  cancelled. A halt or a release names
  no workers. The change goes on by itself: send the same request again until it
  answers 200, after a restart too. Halts and releases are made one at a time: behind an
  unfinished one the next refuses orders at once, or takes them again, but its book
  changes state later, and a scheduled uncross may run on it before that. Until a block has, its `?unblock` answers 409. The `[Controls]`
  line says `is NOT finished`, and a second one without that comes at the end.
- **Check the number.** A participant id nobody uses is accepted, and blocks
  nobody.
- A replica or a replaced primary answers 409: ask the primary. A port without a
  token answers 403. A halted journal answers 503: nothing trades until a
  restart anyway (§7).
- A book resumes in the state it was halted from. The schedule's (§6) changes
  meanwhile are not made up for, but its close is: a book still halted then
  closes, and later opens by the schedule with new orders refused until it is
  resumed, which then leaves it in the schedule's state. `GET /auction` shows a
  book's state.
- Each change is a `[Controls]` line on stderr with the caller's address, a
  `trading_control` log event, and, when it halts or blocks, a webhook alert.

---

## 5. Stopping and restarting

`SIGTERM` or `SIGINT` shuts `OrderEngine` down cleanly: the order port and the
admin port close, new orders are refused, the queues drain, and with a journal the engine
checkpoints every resting order, DAY orders included (§7). `SIGHUP` reloads the
config (§6). No other signal is handled; anything else takes its default
action, which for most signals ends the process without the checkpoint.

```bash
PID=$(cat /var/lib/orderengine/engine.pid)
kill -TERM "$PID"
while kill -0 "$PID" 2>/dev/null; do sleep 0.2; done
grep -F "[Engine] Shutdown complete." /var/lib/orderengine/engine.log
```

If a worker finishes no request for 60 seconds of that drain, or one sync of the
report store takes that long (a disk write that
does not return, most likely), the engine prints `[Engine] FATAL: a worker or the
report store did not finish`, logs `gateway_stop_gave_up`, and exits with code 1 without a final
checkpoint. That is no worse than a `kill -9`: requests still waiting get no
answer, and may or may not be in the journal; everything that was acknowledged
is, and the next start replays it and makes the reports nobody was sent. Look at
the disk first. What follows the drain, the last checkpoint above all, has two
minutes in all: past them the engine prints `[Engine] FATAL: the last checkpoint or
what follows it did not finish` and exits with code 1 too. The journal is then whole,
as it was before that checkpoint or after it, and the next start replays it. A
supervisor that waits less than that
(Docker 10 seconds by default, Kubernetes 30) kills the process before it, to
the same effect. A process inside a disk call the kernel cannot interrupt stays
until that call returns, whichever way it is ended.

**Something is stuck.** A running engine is never stopped for this. It prints
`[Worker] STALLED: ...`, logs `stalled` and sends the alert (§4), once, when for a
minute

- a worker has finished no request although some wait: nothing on its books is
  answered, and with a report store no session hears reports of later records;
- a sync of the report store has not returned: answers go out, reports do not;
- a checkpoint has run without ending: the journal grows. It waits for a stuck
  worker or store sync, or for its own disk writes.

The other books trade on. A worker that sticks just as a checkpoint takes its copy
holds them for 5 seconds: the checkpoint then gives up (`checkpoint_gave_up_on_worker`)
and is tried again. **A kill switch does not get past a stuck
worker:** it cancels on every other worker's books at once, but its answer, and that
of whatever its session sent after it, waits for all of them. Other sessions go on.
`POST /controls` waits 5 seconds, then answers 202 and which workers have not
cancelled, and the admin port goes on (§4). Look at the disk (`dmesg`, `iostat`).
If it does not come back, stop the engine: `SIGTERM`, exit code 1 after a minute or two as above, or `kill -9`, to the
same effect. If it does, the engine goes on by itself; nothing says so but the
answers.

A restart on the same journal replays it before the admin port opens, and the
book comes back in the state it was stopped in, halted or closed included, with
every resting and parked order. A checkpoint order the restart cannot put back
(a price outside a band narrowed since, a smaller order pool) is logged as
`checkpoint_restore_refused` and the engine refuses to start (`FATAL: ...
could not be restored`), leaving the journal as it was: start it with the
configuration that wrote the checkpoint. Any other journal entry the engine
applied when it wrote it and that replay refuses — an order it no longer
admits, a modify or replace it no longer applies — is logged as
`replay_entry_refused` with its sequence number and stops the start the same
way (`FATAL: ... could not be replayed`). Under `--replay-legacy-journal` on
a legacy journal it is a `WARNING` instead, and the engine starts. This one
also names a config file, used in §6. It gives every symbol a price band and
every credentialed participant a position limit, or the engine refuses to start
(§3):

```bash
cat > /etc/orderengine/engine.conf <<'EOF'
log_sink = stderr
instrument.0.min_price = 1
instrument.0.max_price = 200000
instrument.1.min_price = 1
instrument.1.max_price = 200000
participants = 100,101
participant.100.position_limit = 1000000
participant.101.position_limit = 1000000
rate_limit.default_rate = 1000
rate_limit.default_burst = 100
EOF
stdbuf -oL OrderEngine --threads 2 --symbols 2 --port 8080 \
    --journal /var/lib/orderengine/journal.wal --config /etc/orderengine/engine.conf \
    > /var/lib/orderengine/engine.log 2>&1 &
echo $! > /var/lib/orderengine/engine.pid
curl -sf --retry 50 --retry-delay 1 --retry-connrefused http://127.0.0.1:8080/readyz
grep -E "\[Engine\] Replayed [0-9]+ of [0-9]+ recoverable journal entries" /var/lib/orderengine/engine.log
```

---

## 6. Configuration and reload

The config file is `key = value` lines; `#` starts a comment. Every key can be
overridden by an environment variable `OB_<KEY>`, upper-cased with `.` and `-`
turned into `_` (`log_sink` → `OB_LOG_SINK`), and the environment wins over the
file. Keys `OrderEngine` reads:

| Key | When | Effect |
|---|---|---|
| `log_sink` | startup | `stderr` sends structured JSON logs to stderr; `null` (default) discards them. A thread of its own writes them, so a log that is read slowly, or not at all, does not hold trading: up to 4 MiB of lines wait in memory, the next ones are dropped, and the log says how many (`log_lines_dropped`; `logLinesDropped` in `/metrics`). A crash or `kill -9` loses the lines still waiting. The plain-text lines (`[Engine]`, `[Journal]`, `FATAL`) are still written directly by the thread that prints them |
| `alert_webhook_url`, `alert_webhook_format` (`generic`/`slack`/`pagerduty`), `alert_min_level` (`info`/`warning`/`critical`/`fatal`), `alert_routing_key` | startup | Webhook alerts; an unknown format or level, or an `https://` URL, is fatal |
| `instrument.<s>.min_price`, `instrument.<s>.max_price` | startup | Required for every symbol 0..S-1 unless `--no-price-band`. The symbol's price band in ticks of 0.0001, `0 < min_price < max_price`, at most 200,000 ticks wide (a book is 200,001 one-tick slots; the tick is fixed), set before replay. An order or replace priced outside it is rejected with `OutOfPriceRange` before it is acked ([MatchingRules.md](MatchingRules.md) Rule 1.4) |
| `participants`, `participant.<id>.position_limit` | startup | Required unless `--no-risk-limits`: the ids, each below 1024, and each one's position limit (> 0), applied before replay. An order that would take the participant's filled-plus-working position past it is rejected |
| `instrument.<s>.tick_size`, `instrument.<s>.lot_size`, `participant.<id>.otr_limit` | startup | Refused: nothing applies them (the tick is fixed, there is no lot size, the OTR throttle is engine-wide) |
| `gateway_port`, `gateway_bind`, `participant_credentials` | startup | The order port (§8), when the flag is not given |
| `rate_limit.default_rate`, `rate_limit.default_burst` | startup and `SIGHUP` | Default token bucket for every participant: messages a second and the burst it may send at once. Both > 0 or neither (no rate limit); anything else refuses to boot, and on `SIGHUP` keeps the running limit. An order over it is rejected `RateLimitExceeded` |
| `worker_cores` | startup | The CPU each async worker pins itself to, in worker order, numbered as `taskset -c` numbers them (`2,3,4,5`). Unset, worker i takes the i-th CPU the process may run on (its `taskset`, systemd `CPUAffinity=` or cpuset mask), which is CPU i when every CPU is allowed. The `engine_start` log line names each worker's CPU (`worker_cores`, `-` = unpinned). A non-number, a repeat, a CPU outside the process's mask, fewer entries than `--threads`, or any list on macOS (no affinity mask) is fatal |
| `order_pool_capacity`, `trade_history_capacity` | book creation | Book sizing. Read from the file named by `OB_CONFIG_PATH` and from `OB_<KEY>`, **not** from `--config` |

`config/engine.conf.example` also holds `session_schedule` and
`volatility_auction_dwell_ms`, the replication keys (§10) and the `itch_*` keys (§8).

`SIGHUP` re-reads the `--config` file and applies only the rate limit. A file
that no longer loads, or a bad rate, is logged as `[Config] ERROR` and changes
nothing. The main loop checks for it every 100 ms:

```bash
kill -HUP "$(cat /var/lib/orderengine/engine.pid)"
sleep 1
grep -F "[Config] Reload applied" /var/lib/orderengine/engine.log
grep -F "[Config] Rate limit: 1000 msg/s, burst 100 per participant" /var/lib/orderengine/engine.log
```

Thread count, symbol count, ports and the journal path take effect only at a
restart.

On a node that replicates, a file whose bands, limits, rate limit or schedule
would change the configuration hash (§10) while a standby is attached is refused
whole: `[Config] ERROR: reload refused, nothing changed`, with both hashes and
the lines that differ. A standby refuses it always.

---

## 7. The journal

### What it holds and when it is synced

Each accepted order, cancel, modify and trading-state change is appended as a
fixed-size record.
With `--journal-sync group` (the default) a worker syncs at the end of a
request, or of a run of requests queued behind one another (up to 64), which
share the sync; with `immediate` each append is synced before it returns.
Either way the order port answers a request only once a sync has covered its
entry, so an Ack means its entry is on disk and survives `kill -9`. That costs
one sync per order, or per run (§8, "What it costs"). Execution
reports and `/orderbook_md` are held to the same rule: what a request produced
leaves only once its entries are synced, and never if the journal halted
(`gateway_reports_undelivered_total` counts reports for a participant with no
session; they are not replayed on reconnect).

A write or sync error halts the journal (`journal_write_failures_total`, a
`journal.halted` log line). From then on the books are frozen: every request,
the kill switch included, is answered `JournalHalted`, and expiry, DAY and
session sweeps do not run. The admin port's `/book`, `/audit` and `/auction`
answer 503 `journal_halted` until the restart: the book in memory may hold the
request whose record failed. Read the journal for the durable state. Fix the
disk and restart; replay restores what was acknowledged (MatchingRules Rule 2.7).

### Checkpoints

A checkpoint **replaces the journal** with what it takes to rebuild the books;
the fills and cancels before it are gone. Copy the file first if you need that
history. What it keeps:

- one snapshot record per live order: the resting orders level by level, front
  to back, so a restored level keeps its time priority, then the parked ones
  (stops, trailing stops, auction market and on-close orders), each list in its
  queue order, which decides which elected stops fire first and which market
  orders an uncross fills first, and the LOC orders a close released in the
  order PostClose cancels the unfilled ones. A stop keeps its election latch, a trailing
  stop the trigger its trail had ratcheted to, an iceberg what is left of
  its displayed slice, and every order its age (`arrivalSeq`), which an
  auction's self-cross resolution compares;
- each book's session: a begun session's `PreOpen` with its trading date (0 when
  undated), a halted book's pre-halt state, and any state but `Continuous`;
- per book, before its orders, the price band it anchored on its first resting
  order when no band is configured (so a restart without `--config` keeps it);
- per book, the trade-id and arrival counters, the last trade's price and quantity and the
  reference price (the circuit breaker's), so a restored book trips and crosses
  as the one that wrote it would have;
- per book, when a volatility auction's dwell started, so a restart reopens
  it when the live book would have. The start is also journaled when it
  happens, so a restart from the plain journal does too;
- the engine-wide kill switch (`setKillSwitch`) while it is engaged. Each
  engage and release is also journaled when it happens, so any restart, from
  a checkpoint or from the plain journal, comes back with the switch as it was;
- the graduated kill switch (`getKillSwitch()`) while anything is set: each
  participant throttle (a fraction of 0 is a killed participant), each halted
  symbol, a global halt, and which books the switch itself halted, so releasing
  it after a restart resumes them. Every change is journaled too. Throttle
  credit restarts at zero, and `kill()`, which ends the process, is not kept;
- per participant per book, the net position and the orders submitted and
  trades executed (`Position` records), which `maxPositionSize` and `/otr` read.

The engine-wide position limit's positions (`setPositionLimit`) are not
recorded: when the books leave replay mode, at the end of any replay,
checkpoint or not, each is rebuilt as the participant's net position summed over the books plus the signed remaining quantity of its
working orders, parked ones included.

It does not keep a book's VWAP or trade count (read only by the research
bindings) or rejected-order counts. Full replay does not rebuild those either,
nor the order-to-trade throttle's window, which starts at zero after any
restart (it spans a second by default, less than a restart takes), nor the
hierarchical risk manager's tier positions.

Checkpoints run:

- automatically at 250,000 entries or 64 MiB (compiled in; no key changes it);
- in `OrderEngine`, when `--journal-max-mb` is set and the journal reaches it;
- on every clean `OrderEngine` shutdown (§5).

There is no other way to trigger one.

With `--report-store`, a checkpoint first waits until the reports of the records
it drops are stored, since they could not be made again without them. If the
store has failed, or its last sync does not return at a shutdown, the checkpoint is refused, `checkpoint_refused_reports_unstored`
in the log, and the journal keeps growing until the restart §8 asks for.

### The term file

`<journal>.term` is one line, `ob-term v1 term=1 crc=...`: the term this node
writes its records under. A node on its own is at term 1 for good; the file is
there for failover (`docs/HighAvailability.md` §5.3), where a node that forgot
its term could write beside a newer primary. Boot creates it when there is none
and the journal holds nothing above term 1. **Back it up and move it with the
journal.** Boot refuses to start, and changes neither file, when:

- the term file is damaged (`term file <path>: is damaged or is not a term
  file`). Restore it from a copy. On a node that has only ever run alone,
  removing it is safe: the next boot writes term 1.
- the journal holds records of a higher term than the file says, or than no file
  (`holds records of term N, but this node's term file ...`). The file was lost
  or is another node's: restore the one that was beside this journal.

### Inspecting a journal

`JournalReplayCLI` reads a journal without starting the engine. Point it at
a copy, never at the file a running engine is writing:

```bash
cp /var/lib/orderengine/journal.wal /var/lib/orderengine/journal.inspect
JournalReplayCLI --journal /var/lib/orderengine/journal.inspect --stats
JournalReplayCLI --journal /var/lib/orderengine/journal.inspect --tail 20
JournalReplayCLI --journal /var/lib/orderengine/journal.inspect --dump-orders
rm /var/lib/orderengine/journal.inspect
```

`--stats` prints the format, the last log index and term, and counts entries by
type; `--tail N` prints the last N with index, term (both 0 on a checkpoint's
own records), symbol, order id, participant, side, price and quantity, and `--dump-orders` replays the
copy in memory and prints every live order, in queue order, and their number. It
exits 1 if there is no such file or if replay refused a record (each is named):
the book it printed is then not the journaled one.

### What boot does with it

Boot runs `include/JournalBoot.h` and prints the result: `[Engine] Replayed X of Y recoverable journal entries`.

- **Torn final write.** Less than one record after the last whole record, which
  is what a crash partway through a write leaves, is cut at boot and appended
  to `<path>.torn`: `[Journal] Cut a torn final write: N byte(s) ...`. It cannot
  hold a record, so nothing replayable is lost, and the engine starts.
- **Anything longer** may be a corrupt record with valid ones behind it. The
  engine refuses to start (`[Journal] REFUSING TO APPEND: <path> has N byte(s)
  after its last replayable record`, then `[Engine] FATAL: journal at <path>
  could not be opened safely`), leaves the file untouched, and prints the exact
  repair: copy the file aside and `truncate -s <bytes>` it at the end of the
  last replayable record. That discards whatever was behind the damage, so
  reconcile the orders after it by hand.
- **Unreadable journals** (another format version or record size, no valid
  record at all, a damaged v4 header, or a log whose sequence numbers or log
  indexes have a gap or a repeat, or whose term falls) are refused the
  same way. Replay them with the build that wrote them or move them aside.
- **Legacy epoch**: §2.
- **Replayed nothing.** If the journal holds recoverable entries and replay
  applied none, the engine refuses to start rather than serve an empty book.

The replay count is entries applied. An entry the engine applied when it wrote
it and replay refuses (a narrower band at the restart, for one) is logged as
`replay_entry_refused` with its sequence number, and the engine refuses to
start (`[Engine] FATAL: <n> journal entries ... could not be replayed`). Under
`--replay-legacy-journal` on a legacy journal it warns and starts instead. A
cancel that finds no order is not a refusal.

### Before the disk fills

A full disk halts trading (below), so the engine watches the disks it writes to.
`journalDiskFreeBytes`, and with those features on `reportStoreDiskFreeBytes`
and `itchStoreDiskFreeBytes`, are what is left on each:

```bash
curl -sf -H "Authorization: Bearer $OB_ADMIN_TOKEN" http://127.0.0.1:8080/metrics \
    | grep '"journalDiskFreeBytes":[1-9]'
```

Below 10% free it prints `[Disk] LOW: ...` once, sends a critical webhook alert
and logs `disk_low`; it does so again only after 15% was free in between. 0 also
means that the disk could not be asked. The engine frees nothing by itself
except the journal at its checkpoints, and a checkpoint writes the new journal
before it drops the old one. The report store and `--itch-store` only grow: §8
says how to start new ones.

### Write failures

If a write, flush or sync of the journal fails (a full disk, for one), the
journal halts: the process prints `[Journal] HALTED: <what> failed for <path>`,
logs `journal.halted`, and **keeps running with every book frozen**. Every
request is answered `JournalHalted`, expiry and session transitions stop, and
`/readyz`, `/book`, `/auction` and `/audit` answer 503 (§4). Nothing clears a halt but a
restart. Free space, then restart: replay restores everything that was
acknowledged. A cancel, modify or replace whose own record failed changed
nothing: it is recorded before it is applied. A new order, a session transition
or an uncross whose own record failed may have been applied in memory before the
halt; it was never acknowledged, and the restart drops it (MatchingRules Rule 2.7).

A journal the process may not write at all (another user's file) stops the
engine from starting: `opening it for writing failed`. Give it the file (§11,
"The engine's user").

A journal whose file is **removed or replaced while the engine runs** halts at
the next request, which is refused: `finding its file under its name ... failed`.
Do not stop the engine yet. A restart would not find what it acknowledged, but
the open file still holds it: on Linux copy `/proc/PID/fd/N` (the message names
both) to the journal's path, then restart. On macOS there is no such path, so
look for where the file was moved to. Before it halts, `ls -l /proc/PID/fd` shows
N: the journal's path, marked `(deleted)` if it was removed. An idle engine sends the `Journal` alert
(§4) within a second. The same file moved back before the next order halts
nothing and needs no restart; a copy put there does, since the engine goes on
writing into the old one. A standby, replica or witness is stricter: within about a
second, records or none, it halts and takes nothing more, and only a restart ends
that (§10, "A standby that has stopped"). Never rotate or clean up the journal by
hand; checkpoints keep it small.

**If you ran an earlier build:** before `851a1ae` (2026-12-24) an engine whose
journal file existed but could not be opened for writing started, reported ready
and acknowledged every order without saving any. Until the check above
(2026-12-28), one whose file was removed or replaced while it ran did the same
from that moment on. Orders acknowledged in either state were lost at the next
stop, and nothing can bring them back. The sign of the first is a journal that
did not grow while orders were taken.

Stop the engine before the next section:

```bash
PID=$(cat /var/lib/orderengine/engine.pid)
kill -TERM "$PID"
while kill -0 "$PID" 2>/dev/null; do sleep 0.2; done
grep -F "[Engine] Shutdown complete." /var/lib/orderengine/engine.log
```

---

## 8. Order entry

`OrderEngine` takes orders on one TCP port, in the native binary protocol
(`include/TcpGateway.h`): length-prefixed frames, a bare V1 `OrderRequest` or a
V2 frame with a 24-byte header. Each request gets one answer, Ack or Error.
Execution reports follow unasked (V2, `clientRequestId` 0): a
`TradeNotification` to both sides of every fill and an
`OrderUpdateNotification` to the owner for every status change and for the
outcome of each cancel, modify and replace (MatchingRules Rule 2.6). They leave
only after the journal entry behind them is synced. A stop's election is
reported once, as `Triggered` (status value 7), before any fill it makes. A report for a participant with no live session is
counted (`gateway_reports_undelivered_total`) and, without `--report-store`,
lost. A session that takes no byte of what it is owed for 60 s is disconnected
(`gateway_reader_stalled` in the log), and one without `--report-store` also at
1 MiB of queued output. With `--report-store` both get what they missed when
they resume ("Report streams", below). Order ids are scoped by
participant: a cancel, modify or replace names the participant that entered
the order.

| Flag | Environment | Meaning |
|---|---|---|
| `--gateway-port P` | `OB_GATEWAY_PORT` | Listen port, default 9001 |
| `--gateway-bind ADDR` | `OB_GATEWAY_BIND` | Listen address, default `127.0.0.1` |
| `--gateway-allow-plaintext` | `OB_GATEWAY_ALLOW_PLAINTEXT=1` | Let the port listen off loopback with no TLS, on purpose |
| `--participant-credentials FILE` | `OB_PARTICIPANT_CREDENTIALS` | Credentials, one per line as `user:secret:id[,id...]`, then `:drop-copy` ("Report streams") or `:from=ADDRESS` ("Tie a certificate to an account") where wanted |
| `--no-participant-auth` | `OB_NO_PARTICIPANT_AUTH=1` | Accept every claimed participant id, on purpose |
| `--report-store PATH` | `OB_REPORT_STORE` | Keep every execution report for resume and drop copy (below); off unless set |

It refuses to start with no credentials and no `--no-participant-auth`, and
with a credentials file that is unreadable or holds no credentials. A file
readable by group or other draws a warning. A client sends a login frame
(`GATEWAY_FLAG_LOGIN`) before its first order and may then act only as the
participants its credential covers; a failed login closes the connection.

**What an Ack means.** With a journal, the request's entry is on disk (§7). It
does not mean the book took the order: a reject decided while matching
(post-only, FOK, a duplicate id, a cancel of an unknown id) still answers Ack,
and the execution report that follows says what happened.

A participant's `KillSwitch` message (type 5) cancels all of that
participant's resting orders. Each cancel is journaled. The cancels' reports may
come before its Ack, which says that every book is swept. An Error
`QueueBackpressure` says that a worker's queue was full and its books were not:
send it again. It is a one-shot sweep,
not a halt: the participant can send new orders straight away. To keep it out,
an operator blocks it (§4, "Stopping trading by hand").

Market data goes to the shared-memory segment `orderbook_md`, written from the
order port's thread once the journal entry behind each update is synced. Every
entry names its book in `symbolId`. When the order port's report queue drops
an update (`gatewayReportsDropped`), the gateway's snapshot of that book is
republished on it: a Snapshot entry with the best five levels a side, which a
reader takes as the symbol's whole book, then an Add entry for each deeper
level; the reader is right again from there. A subscriber that falls a lap
behind the ring (`[GAP]` in `MdSubscriber`) gets no snapshot on demand: it has
nothing to resync from until the next such snapshot or a restart.

### Heartbeats

The order port closes a logged-in session that sends nothing for 60 s. Any
frame counts; a client with nothing to say sends the heartbeat: a V2 header with
flag `4` (`GATEWAY_FLAG_HEARTBEAT`) and no payload, 28 bytes with its length
prefix (`makeGatewayHeartbeat` in `include/TcpGateway.h`). Every 20 s is ample.
The answer is an Ack with the heartbeat's `clientRequestId`, in request order:
it follows the answer of every request sent before it, so a late one means the
requests ahead of it are waiting too. A client that never sends one is treated
as before.

With participant auth on, a connection has 60 s from its accept to log in,
whatever it sends before that: a heartbeat or an order before the login is
refused with an Error and does not keep the connection. An engine older than
this frame answers it "Unsupported gateway frame flags" and closes the
connection, so upgrade the engine before the clients.

### TLS on the order port

`OrderEngine` speaks no TLS. Its order port listens on `127.0.0.1` and refuses
to boot on any other address unless `--gateway-allow-plaintext` (§3), so a
client off the host reaches it through a TLS sidecar on the same host:
stunnel with [`deploy/tls/stunnel.conf`](../deploy/tls/stunnel.conf). That file
accepts TLS 1.2 and up (1.3 whenever the client offers it) with forward-secret
AEAD suites only, listens on 9443 and forwards to `127.0.0.1:9001`.
`docker-compose.yml` runs it as `tls-sidecar` in the engine's network namespace,
with a second service for the admin port (§11, "Docker"), and publishes only
9443 for order entry. `GatewayTlsSidecarTest` runs the file end to end, and
`scripts/compose_smoke.sh` the compose deployment. The engine logs every client behind the sidecar as `127.0.0.1`;
stunnel's log has the real address.

Which ports carry what:

| Port | Carries | TLS |
|---|---|---|
| Order entry (`--gateway-port`, 9001) | Logins (user and secret) and orders | Required: loopback behind this sidecar, or `--gateway-allow-plaintext` on purpose |
| Admin (`--port`, 8080) | The bearer token, the book, risk state | Loopback by default. Compose serves it as TLS on 8443, on the host's loopback unless `OB_ADMIN_PUBLISH` widens it (§11). The Docker image keeps it on the container's loopback; `OB_ADMIN_BIND=0.0.0.0` widens it, in plaintext, for a probe from outside: keep that inside a network you trust |
| ITCH retransmission and snapshots (SoupBinTCP) | Public market data. The login's password field is not checked, so a client need not send one | None needed; loopback by default |
| ITCH feed and re-requests (MoldUDP64, UDP) | Public market data, no credentials | Not encrypted, by choice: it is what a venue multicasts to every subscriber |

**Issue a certificate.** Your CA signs `server.csr`; for a trial, a private CA
does. The certificate must name the host clients dial (here `localhost`). Keep
the key `600`.

```bash
mkdir -p /etc/orderengine/tls
(
  cd /etc/orderengine/tls
  openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
      -keyout ca.key -out ca.crt -days 365 -subj "/CN=orderengine-trial-ca" \
      -addext keyUsage=critical,keyCertSign,cRLSign
  openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
      -keyout server.key -out server.csr -subj "/CN=localhost"
  printf '%s\n' subjectAltName=DNS:localhost extendedKeyUsage=serverAuth \
      authorityKeyIdentifier=keyid > server.ext
  openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
      -days 90 -extfile server.ext -out server.crt
  chmod 600 server.key ca.key
)
```

**Who owns the key.** `server.key` belongs to the user stunnel runs as and is
readable by nobody else. The compose sidecar runs as uid 10001 (no name on the
host is needed), so there:

<!-- runbook-smoke: skip — for the compose deployment; scripts/compose_smoke.sh runs it that way -->
```bash
sudo chown 10001 /etc/orderengine/tls/server.key
sudo chmod 400 /etc/orderengine/tls/server.key
sudo chmod 644 /etc/orderengine/tls/server.crt
sudo chmod 755 /etc/orderengine/tls
```

A key it cannot read stops the sidecar: `docker compose ps` shows it
restarting, its log says `Permission denied`, and 9443 and 8443 refuse
connections. A rotated key needs the same owner before the `SIGHUP`; one it
cannot read leaves the old certificate in use. Keep `ca.key` out of a
production directory altogether: the sidecar needs only `server.crt` and
`server.key`. When you run stunnel yourself, as below, give it a user of its
own and that user the key.

**Run it.** From a checkout of this repository, on the engine's host: the
shipped file with the certificate directory pointed at the one above. stunnel
stays in the foreground (`foreground = yes`); run it under your supervisor.

```bash
sed 's#/etc/stunnel/certs/#/etc/orderengine/tls/#' deploy/tls/stunnel.conf \
    > /etc/orderengine/tls/stunnel.conf
stdbuf -oL OrderEngine --threads 2 --symbols 2 --port 8080 \
    --config /etc/orderengine/engine.conf \
    --journal /var/lib/orderengine/journal.wal \
    > /var/lib/orderengine/engine.log 2>&1 &
echo $! > /var/lib/orderengine/engine.pid
curl -sf --retry 50 --retry-delay 1 --retry-connrefused http://127.0.0.1:8080/readyz
stunnel4 /etc/orderengine/tls/stunnel.conf > /var/lib/orderengine/stunnel.log 2>&1 &
echo $! > /var/lib/orderengine/stunnel.pid
until (exec 3<>/dev/tcp/127.0.0.1/9443) 2>/dev/null; do sleep 0.2; done
```

**Check it.** A handshake that verifies the certificate and negotiates TLS 1.3;
TLS 1.1 refused; the engine's port answering on loopback only; the date to
renew by.

```bash
openssl s_client -connect 127.0.0.1:9443 -servername localhost -brief \
    -CAfile /etc/orderengine/tls/ca.crt -verify_return_error \
    < /dev/null > /var/lib/orderengine/tls-check.txt 2>&1 || true
grep -F "Protocol version: TLSv1.3" /var/lib/orderengine/tls-check.txt
grep -F "Verification: OK" /var/lib/orderengine/tls-check.txt
if openssl s_client -connect 127.0.0.1:9443 -tls1_1 -cipher 'DEFAULT:@SECLEVEL=0' \
    < /dev/null > /dev/null 2>&1; then echo "TLS 1.1 was accepted"; false; fi
grep -F "Order Gateway listening on 127.0.0.1:9001" /var/lib/orderengine/engine.log
openssl x509 -in /etc/orderengine/tls/server.crt -noout -enddate
```

**Rotate the certificate.** Put the new certificate and key in place of the old
ones, then `SIGHUP` stunnel: it re-reads its configuration and both files, new
connections get the new certificate, and sessions already open keep theirs. The
engine is not touched. Check that the certificate served is the file's:

```bash
(
  cd /etc/orderengine/tls
  openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
      -keyout server.key.new -out server.csr -subj "/CN=localhost"
  openssl x509 -req -in server.csr -CA ca.crt -CAkey ca.key -CAcreateserial \
      -days 90 -extfile server.ext -out server.crt.new
  chmod 600 server.key.new
  mv server.key.new server.key
  mv server.crt.new server.crt
)
kill -HUP "$(cat /var/lib/orderengine/stunnel.pid)"
served() {
  openssl s_client -connect 127.0.0.1:9443 -servername localhost < /dev/null 2>/dev/null \
      | openssl x509 -noout -fingerprint -sha256
}
want=$(openssl x509 -in /etc/orderengine/tls/server.crt -noout -fingerprint -sha256)
for _ in $(seq 50); do [ "$(served)" = "$want" ] && break; sleep 0.2; done
[ "$(served)" = "$want" ]
```

A reload that fails (a key that does not match its certificate, a file it cannot
read) keeps the old configuration and logs the error in stunnel's log; check it
after every rotation.

**Require client certificates (mTLS).** Three files join the certificate
directory: `client-ca.crt`, the CA that signs your participants' certificates;
`client-ca.crl`, its list of revoked ones; and, in compose, your own
`stunnel.conf`. Make the CA and an empty list, on a machine of your own: its key
has no business on the engine's host. `firm-a` is the participant's name, and
the certificate must carry it as a DNS name.

```bash
mkdir -p /root/client-ca
(
  cd /root/client-ca
  openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
      -keyout client-ca.key -out client-ca.crt -days 365 -subj "/CN=orderengine-client-ca" \
      -addext keyUsage=critical,keyCertSign,cRLSign
  printf '%s\n' '[ca]' 'default_ca = client_ca' '[client_ca]' 'database = index' \
      'crlnumber = crlnumber' 'default_md = sha256' 'default_crl_days = 30' > ca.cnf
  touch index
  echo 01 > crlnumber
  openssl ca -config ca.cnf -keyfile client-ca.key -cert client-ca.crt -gencrl -out client-ca.crl
  for firm in firm-a firm-b; do   # better: the firm makes its key and sends you the .csr
      openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
          -keyout "$firm.key" -out "$firm.csr" -subj "/CN=$firm"
      printf '%s\n' "subjectAltName=DNS:$firm" extendedKeyUsage=clientAuth > "$firm.ext"
      openssl x509 -req -in "$firm.csr" -CA client-ca.crt -CAkey client-ca.key -CAcreateserial \
          -days 90 -extfile "$firm.ext" -out "$firm.crt"
  done
)
cp /root/client-ca/client-ca.crt /root/client-ca/client-ca.crl /etc/orderengine/tls/
chmod 644 /etc/orderengine/tls/client-ca.crt /etc/orderengine/tls/client-ca.crl
```

Then uncomment the last three settings of `stunnel.conf` (`verifyChain`,
`CAfile`, `CRLfile`) and `SIGHUP`. A client without a certificate that chains to
that CA, or with a revoked one, fails the handshake and never reaches the
engine; the `user:secret` login still applies on top.

```bash
sed -i -e 's/^;verifyChain = yes/verifyChain = yes/' \
       -e 's#^;CAfile = .*#CAfile = /etc/orderengine/tls/client-ca.crt#' \
       -e 's#^;CRLfile = .*#CRLfile = /etc/orderengine/tls/client-ca.crl#' \
    /etc/orderengine/tls/stunnel.conf
```

**Tie a certificate to an account.** The above lets any certificate use any
account whose secret it knows. To hold each account to its own certificate, add
`stunnel-participant.conf` once per participant, each with its name and an
address of its own in `127.0.1.0/24` (Linux; macOS has only `127.0.0.1`):

```bash
address=1
for firm in firm-a firm-b; do
    sed -e "s/firm-a/$firm/g" -e "s/127\.0\.1\.1/127.0.1.$address/g" \
        -e 's#/etc/stunnel/certs/#/etc/orderengine/tls/#' deploy/tls/stunnel-participant.conf \
        >> /etc/orderengine/tls/stunnel.conf
    address=$((address + 1))
done
kill -HUP "$(cat /var/lib/orderengine/stunnel.pid)"
# FIRM CERTIFICATE: does the sidecar take that certificate under that firm's name?
# TLS 1.2, where s_client hears a refusal before it exits.
taken() {
  openssl s_client -connect 127.0.0.1:9443 -tls1_2 -servername "$1" \
      -cert "/root/client-ca/$2.crt" -key "/root/client-ca/$2.key" < /dev/null > /dev/null 2>&1
}
for _ in $(seq 50); do taken firm-b firm-a || break; sleep 0.2; done
taken firm-a firm-a
taken firm-b firm-b
if taken firm-a firm-b; then echo "firm-b's certificate was taken as firm-a's"; false; fi
```

and end each account's line in the credentials file with that address, then
restart the engine (credentials are read at start):

<!-- runbook-smoke: skip — lines of the credentials file, not commands -->
```
firm-a:s3cret:100,101:from=127.0.1.1
firm-b:0th3r:200:from=127.0.1.2
```

The sidecar connects to the engine from `127.0.1.1` only for a client that
showed `firm-a`'s certificate, and the engine refuses `firm-a`'s login from any
other address: another firm's certificate, or none, does not get in with a
stolen secret. The client must ask for its name (`sni = firm-a` in
`stunnel-client.conf`; the TLS server name in any other client); one that does
not is served as before and can log in only to accounts with no `from=`. The
refusal reads `login rejected`, like a bad secret; the engine's
`gateway_login_rejected` log line has the address it came from (`remote`). Give
every account a `from=`: one without is still held by its secret alone. The
standby's file needs the same lines (§10). This guards against clients: a
process on the engine's host can connect from any loopback address.

In compose, write that file into the certificate directory and point the
sidecar at it, with the admin port's section after it:

<!-- runbook-smoke: skip — for the compose deployment -->
```bash
cat deploy/tls/stunnel.conf deploy/tls/stunnel-admin.conf > /etc/orderengine/tls/stunnel.conf
# uncomment the three settings and add the participants, as above, leaving the
# /etc/stunnel/certs/ paths as they are: the directory is mounted there. Then:
OB_TLS_CONF=/etc/stunnel/certs/stunnel.conf docker compose up -d   # keep it in .env
```

**Revoke a certificate** that was stolen or is no longer wanted: add it to the
list, put the new list in place, `SIGHUP`. You need only the certificate, not
its key.

```bash
(
  cd /root/client-ca
  openssl ca -config ca.cnf -keyfile client-ca.key -cert client-ca.crt -revoke firm-b.crt
  openssl ca -config ca.cnf -keyfile client-ca.key -cert client-ca.crt -gencrl -out client-ca.crl
)
cp /root/client-ca/client-ca.crl /etc/orderengine/tls/client-ca.crl.new
mv /etc/orderengine/tls/client-ca.crl.new /etc/orderengine/tls/client-ca.crl
kill -HUP "$(cat /var/lib/orderengine/stunnel.pid)"
for _ in $(seq 50); do taken firm-b firm-b || break; sleep 0.2; done
if taken firm-b firm-b; then echo "the revoked certificate is still taken"; false; fi
taken firm-a firm-a
```

- **`SIGHUP` does not close a session already open.** If the thief may be
  connected, restart the sidecar instead (`docker compose restart tls-sidecar`):
  every client is dropped and logs in again, and resting orders stay. Change the
  account's secret too if it may have gone with the key.
- **The list expires** (30 days here). Past its date every client is refused, so
  make a new one (the `-gencrl` line) and `SIGHUP` well before, revoked
  certificates or not.
- A reload that cannot read the list keeps the old one, and says so only in
  stunnel's log. Check as above that the certificate is refused.

**What a client does.** Any TLS client works: connect to the venue's 9443 with
TLS 1.2 or later, check the certificate against the venue's CA, then speak the
order protocol unchanged inside it. For a client written to talk plain TCP,
stunnel in client mode is enough: [`deploy/tls/stunnel-client.conf`](../deploy/tls/stunnel-client.conf)
listens on the client's own `127.0.0.1:9001` and carries each connection to the
venue over TLS, checking its certificate and host name (and, under mTLS,
presenting the client's certificate and asking for its account by name). Every
connection is a full handshake: the sidecar does not resume TLS sessions, which
would carry one certificate's session into another's account.

**When the sidecar is down.** Nothing reaches the order port from off the host:
clients get connection refused on 9443, and every session that came through the
sidecar is closed. The engine keeps running and keeps every resting order (a
disconnect cancels nothing); restart stunnel and clients log in again. In
compose, `tls-sidecar` lives in the engine container's network namespace:
`docker compose restart engine-primary` restarts it too, but an engine
container restarted any other way (its own restart policy) leaves the sidecar
outside the new namespace, so `docker compose restart tls-sidecar` after it.

Stop both before the next section:

```bash
kill "$(cat /var/lib/orderengine/stunnel.pid)"
PID=$(cat /var/lib/orderengine/engine.pid)
kill -TERM "$PID"
while kill -0 "$PID" 2>/dev/null; do sleep 0.2; done
grep -F "[Engine] Shutdown complete." /var/lib/orderengine/engine.log
```

### ITCH market-data feed

Order-level market data, off unless `--itch-dest` is set. The rules the feed
keeps are MatchingRules §13; what follows is how to run it and what a
subscriber does. `tests/ItchFeedClient.h` is a subscriber that follows them,
and `OrderEngineItchFeedTest` and `OrderEngineItchTier2Test` run it against
the binary.

| Flag | Environment | Default | Meaning |
|---|---|---|---|
| `--itch-dest IPV4:PORT` | `OB_ITCH_DEST` | off | Where every MoldUDP64 datagram goes: a multicast group or a unicast address. The feed is off unless this is set |
| `--itch-dest-b IPV4:PORT` | `OB_ITCH_DEST_B` | off | Line B: every datagram is sent here too (below, "Two lines"). Another group or port than `--itch-dest` |
| `--itch-interface ADDR` | `OB_ITCH_INTERFACE` | routed | This host's address on the network the multicast leaves by; only with a multicast `--itch-dest`. An address the host does not have refuses to boot |
| `--itch-interface-b ADDR` | `OB_ITCH_INTERFACE_B` | routed | The same for `--itch-dest-b` |
| `--itch-session S` | `OB_ITCH_SESSION` | OBENGINE | The MoldUDP64 session: 1 to 10 printable characters, no spaces. On a node that replicates 1 to 4 (default OB), and the term follows: `OB000007` (below, "After a failover") |
| `--itch-seq-file PATH` | `OB_ITCH_SEQ_FILE` | — | Where the feed keeps its sequence. Required unless `--no-journal`; its directory must be writable |
| `--itch-retransmit-port P` | `OB_ITCH_RETRANSMIT_PORT` | 0 | The SoupBinTCP retransmission service; 0 runs none, and a lost datagram is then gone |
| `--itch-retransmit-bind ADDR` | `OB_ITCH_RETRANSMIT_BIND` | 127.0.0.1 | The service's listen address, loopback like the admin port; only with a port |
| `--itch-ttl N` | `OB_ITCH_TTL` | 1 | Multicast TTL, 0 to 255 |
| `--itch-store PATH` | `OB_ITCH_STORE` | — | The retransmission store: every message the feed sends, on disk, so both re-request ports answer for the whole session across restarts (below). Needs `--itch-seq-file`, a path of its own and a writable directory. Without it they hold the last 65536 messages of this engine life, in memory |
| `--itch-request-port P` | `OB_ITCH_REQUEST_PORT` | 0 | The UDP MoldUDP64 re-request server (standard 20-byte requests); 0 runs none |
| `--itch-request-bind ADDR` | `OB_ITCH_REQUEST_BIND` | 127.0.0.1 | Its listen address; only with a port. Read MatchingRules Rule 13.8 before widening it |
| `--itch-snapshot-port P` | `OB_ITCH_SNAPSHOT_PORT` | 0 | The SoupBinTCP snapshot service for late joiners; 0 runs none |
| `--itch-snapshot-bind ADDR` | `OB_ITCH_SNAPSHOT_BIND` | 127.0.0.1 | Its listen address; only with a port |
| `--itch-heartbeat-ms MS` | `OB_ITCH_HEARTBEAT_MS` | 1000 | A heartbeat after this long with nothing sent, 0 to 60000; 0 sends none, and a subscriber that lost the last datagram before a quiet spell learns of it only from the next data |

Each is also a config key (`itch_dest`, `itch_session`, ...), read after the
flag and the environment. Any bad value refuses to boot, and so does an
`--itch-*` option without `--itch-dest`, because it would change nothing:

<!-- runbook-smoke: skip — sample output, not a command -->
```text
[ITCH] FATAL: refusing to start:
  - --itch-ttl '300': not a number from 0 to 255 (the multicast TTL)
  - --itch-seq-file: required with a journal. Without it a restarted feed starts its sequence at 1 again and subscribers drop every new message as a duplicate; set --itch-seq-file PATH (OB_ITCH_SEQ_FILE)
```

**Two lines.** With `--itch-dest-b` every datagram leaves twice, the same bytes
to each destination, so a subscriber that takes both misses only what both lose.
Give the lines separate networks, or a switch takes both:

<!-- runbook-smoke: skip — settings for a host with two networks -->
```ini
itch_dest        = 239.1.1.1:26400
itch_interface   = 10.0.0.5
itch_dest_b      = 239.1.1.2:26400
itch_interface_b = 10.0.1.5
```

A subscriber joins both groups and feeds both into one sequence: it applies
whichever copy of a number arrives first and drops the other
(`MoldUDP64Subscriber` does, given both). On a gap it waits a moment for the
other line's copy before it re-requests. Re-requests and snapshots serve both
lines alike. `itchSendFailures` and `itchSendFailuresB` count what the host
refused to send on each; loss beyond the host shows only at subscribers. The
engine never waits for a card: one that takes nothing fills its socket's buffer,
after which its line loses datagrams, and those are counted there. The other line
and the order port go on. The buffer asked for is 4 MiB, and Linux gives no more
than `net.core.wmem_max`: raise that if a burst, such as a start of day of many
orders, counts failures on a healthy card. Both
lines leave one engine: they do not cover its failure (§10).

**Which port is for what.** Subscribers take the live feed at `--itch-dest`.
An off-the-shelf MoldUDP64 client re-requests a gap at `--itch-request-port`
(UDP); keep it on loopback, or behind the filtering Rule 13.8 lists, because a
spoofed request makes it send to someone else, up to 0.75 MB/s, and uses up
that address's budget. A subscriber on another host
re-requests at `--itch-retransmit-port` (SoupBinTCP, which also says when a
range is gone). A subscriber that starts mid-session takes the book at
`--itch-snapshot-port`. Boot prints each one that runs, where re-requests are
served from and the heartbeat:

<!-- runbook-smoke: skip — sample output, not a command -->
```text
[ITCH] Publishing ITCH 5.0 over MoldUDP64 to 239.1.1.1:26400, session OBENGINE, start of day sent (9 messages, next sequence 10); retransmission on 127.0.0.1:26401; UDP re-request on 127.0.0.1:26402; snapshots on 127.0.0.1:26403; re-requests served from the store /var/lib/orderengine/itch.store; heartbeat every 1000 ms idle
```

A feed with a sequence file and no store boots, and serves re-requests only
from the last 65536 messages of the current engine life; production sets
`--itch-store` next to the sequence file.

**What is on the wire.** One MoldUDP64 session carries every symbol; a
message's stock locate is its symbol id + 1, and locate 0 carries only the
venue's own `S` events. Messages share datagrams of at most 1472 bytes; each
datagram goes out when full or at the end of the order port's event-loop pass
(at least every 10 ms), and after 1 s with nothing else sent the feed sends a
heartbeat (MatchingRules Rules 13.9, 13.10). An orderly stop ends with
MoldUDP64 End of Session. The
feed is published from the order port's thread, behind the execution reports:
an update leaves only once the journal entry behind it is synced, so the feed
never shows a trade the journal could still refuse. An engine life starts with
`S` (System Event) code `O`, then for each symbol `R` (Stock Directory), `H`
(Trading Action, its state) and an `A` for every displayed order (bids then
asks, best price first, in time priority). Each trading-state change is an `H`:
`T` continuous, `Q` pre-open and the auctions, `H` halted and after the close.
The venue's day is `S` at locate 0 (MatchingRules Rule 13.14): code `S` when the
first symbol enters its pre-open, `Q` when the first one opens, `M` then `E` when
the last one closes. A start sends the one of `S`, `Q`, `E` that holds, after the
books, so a subscriber sees it again after every restart. An orderly
shutdown ends with `S` code `C`; events the order port had not yet sent when it
stopped are not sent, and the next start of day resyncs every symbol.

**Watching it.** `/metrics` (§4) carries `itchMessagesSent`,
`itchDatagramsSent` (heartbeats and End of Session included),
`itchSendFailures` (datagrams this host refused to send; with `--itch-dest-b`
also `itchDatagramsSentB` and `itchSendFailuresB`),
`itchHeartbeatsSent`, `itchResyncs`, `itchSeqPersists` and `itchHalted`; with
`--itch-store` `itchStoreFailed` (1: the disk filled and the store stopped,
below); with `--itch-snapshot-port` `itchSnapshotsServed`; with
`--itch-request-port` `itchRequestsServed`, `itchRequestsIgnored` (malformed or
another session), `itchRequestsThrottled` (over the budget of bytes per source
or in all, dropped unanswered: a subscriber far behind, or forged sources if it
keeps climbing), `itchRequestMessagesResent` and
`itchRequestSendFailures`. `/prometheus` carries the same names. Also on both:
the order port's `gatewayReportsDropped`, `gatewaySnapshotsQueued` and
`gatewayBooksAwaitingResync`: a dropped report is an event the feeds missed,
and both the ITCH feed and `/orderbook_md` resync that symbol at its next
durable step. If the
sequence file cannot be written when the feed needs its next block of
numbers, the feed halts: stderr gets one `[ITCH] HALTED:` line, `itchHalted`
turns 1, and nothing more is sent until a restart. Orders still trade. Fix the
file's directory and restart; subscribers recover from the new start of day.

**On a gap.** Track the next expected sequence. A datagram whose first
sequence is above it means messages were lost, and so does a heartbeat
(message count 0) whose sequence is above it: the heartbeat carries the next
number the feed will use, so it reveals a loss at the tail that no later data
would. Apply nothing past the hole (hold what arrived ahead of it), and ask
for the missing range.

An off-the-shelf MoldUDP64 client asks the feed's MoldUDP64 request port, when
OrderEngine runs one (the flags table above lists it): send
it one UDP datagram of 20 bytes (the session, space-padded to 10; the first
missing sequence, 8 bytes big-endian; the count, 2 bytes big-endian), and the
answer comes back to the address and port you sent from, as ordinary
downstream packets of the same session: feed them through the same sequencer
as the live feed. At most 256 messages are answered per request (ask again
from the first number still missing). A request over the server's budget (512
datagrams a second per source address, 2048 in all) gets no answer either:
wait a few milliseconds and ask again; all of the last 65536 messages come
back in about 4 seconds. The port is on loopback unless the operator
widens it (MatchingRules Rule 13.8 says what must be in place first), so a
client on another host normally uses the SoupBinTCP port below. MoldUDP64 has
no "unavailable" answer: if nothing comes back for a number below the feed's
next sequence, ask the SoupBinTCP port, which says unavailable with `Z`, or
treat the range as unavailable (below).

Over SoupBinTCP, log in with a blank session (the current one),
then send UnsequencedData with an 11-byte payload: `R`, the first missing
sequence (8 bytes, big-endian) and a count (2 bytes, big-endian; at most 1024
are served per request, 0 asks for 1024). The service sends each message back
as SequencedData, in order: the k-th is the first sequence plus k. Apply them,
then what you held. Both ports serve the same journal: the last 65536 messages of this engine
life, in memory, or with `--itch-store` every message of the session (below). Over SoupBinTCP, a range that starts below
what it holds is answered with the part it does hold, then End of Session
(`Z`), and the connection closes (MatchingRules Rule 13.7): every number below the first one
received is gone for good. Step over it, and treat every symbol's book as
unreliable until that symbol's next resync marker, or until the next `S` `O`,
or join again as a late joiner (below) where the snapshot service runs.

**On a resync marker.** `S` with event code `R` (a venue extension, not in ITCH
5.0) and a symbol's stock locate means the feed lost that symbol's events
behind the order port. Clear that symbol's book and rebuild it from what
follows: a `D` for every order the feed had announced, then an `A` for every
displayed order in the start-of-day order. A subscriber that ignores the code
still ends with the right book.

**After an engine restart.** With `--itch-seq-file` the sequence continues
under the same session; nothing restarts at 1. After an orderly stop the new
life starts at the next number; after a crash it may skip up to 65535 numbers,
which the retransmission service answers as unavailable. The new life's `S`
`O` means clear every book, and each symbol's `R` is followed by its resync
marker: the messages that follow are the book the journal replayed. A
subscriber that kept running applies them in sequence like anything else.
Without a retransmission store, messages from before the restart are gone
from the retransmission service, which starts empty. With one, the service
answers for every number the session sent and stored, before the restart as
after it; the numbers a crash skipped, and an unsynced tail an operating-system
crash lost, are answered with `Z` at once (MatchingRules Rule 13.7). Under
`--no-journal` without a
sequence file every boot starts at 1 again under the same session, and a
running subscriber drops the new messages as duplicates: give each boot a new
`--itch-session`, or restart the subscribers with the engine.

**After a failover.** On a node that replicates (§10) each primary publishes in a session of
its own, named by its term: `OB000007`, then `OB000008`. A subscriber takes the highest it has
seen, clears every book, expects number 1 again, and ignores every lower one, where a primary
that was replaced may go on sending heartbeats (MatchingRules Rule 13.12). It asks the **new**
primary for what it missed. Trade messages the old primary had not sent when it died are not
sent by the new one; the books are right without them. The sequence file and the store get the
session's name at the end (`itch.seq.OB000007`): those of terms before the current one can be
deleted.

**The retransmission store.** With `--itch-store PATH` (it requires
`--itch-seq-file`), every message the feed
sends is also written to it, and re-requests are answered from it however old.
Keep it next to the sequence file, on a local disk the engine can write. It
grows by 64 bytes a message, 64 MB per million (a 64-byte header, then one
fixed record per message), for the life of the session: it is never trimmed.
It is written once per datagram, immediately before the datagram leaves, and
never synced, so it costs the order port's thread one `write(2)` a datagram
(about 44 messages in a burst) and no disk flush, and every number on the wire
is in the store first. The store and the sequence
file are one session: to start a new session at 1, remove both. A store
without its sequence file refuses to boot (the restarted sequence would send
its numbers again), as does a store of another session or one with a damaged
record before its end; the error names the file. A store that is moved aside
alone starts empty under the same session, and the numbers it held are then
answered as unavailable. A torn tail from a crash mid-write is cut at boot and
logged as `mold_store_torn_tail`. If the disk fills, the feed logs
`mold_store_failed` once, stops writing the store and keeps publishing; the
numbers after that are answered as unavailable until a restart reopens it.

**Joining late.** A subscriber that starts mid-session sees executions and
deletes for orders it never saw added. Where the venue runs the snapshot
service (`--itch-snapshot-port`, on loopback unless `--itch-snapshot-bind`
widens it), it gets the book instead (MatchingRules Rule 13.11):

1. Join the multicast feed first and buffer every message with its sequence
   number; apply nothing yet.
2. Connect to the snapshot port and send a SoupBinTCP Login Request with the
   feed's session (or a blank one). Apply what arrives as Sequenced Data: `S`
   `O` (clear every book), then per symbol its `R`, its `H` and an `A` per
   resting order in time priority.
3. The last message is End of Snapshot: `G` and 20 digits, the sequence
   number N of the first live message the snapshot does not contain. Then
   End of Session (`Z`), and the connection closes.
4. Discard buffered live messages numbered below N; apply those at or above N
   in sequence, then carry on with the live feed. If the buffer does not
   reach back to N, re-request the missing range (above). A `D` for an order
   you do not hold is not an error: an order executed to zero is not in the
   snapshot, and its `D` may follow.

The service refuses a ninth connection, a peer connecting more than 4 times
in a burst (then once a second), a connection that has not logged in within
5 s, and one that has not read the whole snapshot within 10 s of logging in;
all of them are closed, so reconnect later. A snapshot is the book as the
feed published it, never the engine's live book, which can be ahead.

### Report streams: resume and drop copy

With `--report-store PATH`, each participant's execution reports form a
stream numbered 1, 2, 3, ... with no gaps, kept in that file across restarts.
A report is written there and synced before it leaves for any socket, so a
client never holds a number a restart cannot send again. The wire side is
"Report streams" in `include/TcpGateway.h`:

- **Resume.** After its login a session sends one resume frame
  (`GATEWAY_FLAG_RESUME`) per participant: "the reports after N". The Ack's
  `sequenceId` is the stream's last number; the reports N+1 to it follow in
  order, paced so the backlog never fills the session's 1 MiB of output, then
  that participant's live reports, never mixed into the replay. From its first
  resume a session's reports arrive tagged (`GATEWAY_RESPONSE_FLAG_STREAM`:
  the response, then its participant and number). A client keeps the last
  number it processed per participant and resumes after it; one that never
  sends a resume frame gets exactly the frames it always got.
- **Refusals** (an Error; the connection stays up): before a login, for a
  participant the credential does not cover, with `--no-participant-auth`
  (a claimed participant is no reason to hand out its history), without
  `--report-store`, and for a point beyond the stream's end. The message names
  the end; after a store reset (below) streams start again at 1 and the client
  resumes from 0.
- **Drop copy.** A credential line with a field `drop-copy` after its ids is a drop
  copy: `audit:secret:100,101:drop-copy` covers participants 100 and 101,
  `surveillance:secret:*:drop-copy` every participant. Its session hears every
  report of those participants, tagged, resumes each like any session, and
  each order it sends (the kill switch included) is refused with an Error. A
  drop copy acts for nobody, so it needs no position limit. Without a store it
  still hears them live, numbered 0.

**Where it lives.** A path of its own on the journal's local disk (§2); the
same path as the journal refuses to boot, as does a directory the engine cannot
write. A new store's directory is synced when the file is created.

**How big.** A 64-byte header, then one fixed record per report (200 bytes in
the builds measured: the header names the size, `record=`). A fill makes one
report per side; an order makes one more for each status change (accepted,
filled, cancelled). With a journal each flush adds one more record, its mark,
so the file holds up to twice as many records as reports: the fewer reports
share a flush, the nearer to twice. Budget 200 MB per million reports plus as
much again for marks, and 4 bytes of memory per report for the index, rebuilt
by reading the whole file at boot. Marks take no memory.

**What it costs.** The order port's event thread waits for no sync. A
request's answer leaves once a synced step end of its worker covers it: with
`--journal-sync group` (the default) a worker syncs at the end of a request, or
of a run of requests queued behind one another (up to 64), which share the
sync; with `immediate` each append syncs. With `--report-store`, what a pass of
the loop released is written (one `pwrite`) and synced (`fdatasync`,
`F_FULLFSYNC` on macOS) on the store's own thread, one sync at a time, before
any of it is sent. A client sending one order at a time waits for one journal
sync per answer and gets its reports a store sync later; its next order's
journal sync runs while that store sync does, and a disk that serializes the
two makes it wait. Orders in flight together share syncs. A session with 256
answers waiting is not read until half have gone out. If its connection is reset
meanwhile it is dropped at once; a client that only ended its sending side keeps
its session, and its answers, until it is read again.

Answers do not wait for the report store, reports do. A client that sends
thousands of orders without waiting for their reports, or kills thousands at
once, can be owed more of them than a session's output holds. Past 512 KiB
queued it is sent the rest from the store as it reads, in order, as after a
resume, and those count in `gatewayReportsReplayed`. Without `--report-store`
it is disconnected at 1 MiB.

`benchmarks/ReportStoreBenchmark DIR OrderEngine [-- extra flags]` measures it
on your disk. What it printed on two (2026-12-22; IOCs against a resting sell,
`--symbols 4 --threads 4`, loopback; microseconds per IOC, means; before is
`1545888`, the order port waiting out each request and the store syncing on
the event thread, under Immediate; ranges are 2-3 runs, interleaved):

| | M3 Pro, APFS: before · group · immediate | ubuntu:24.04 container on that Mac (OrbStack), a docker volume: before · group · immediate |
|---|---|---|
| lockstep, journal only | 3,050–3,080 · 3,110–3,340 · 3,120–3,340 | 3,090–3,230 · 659 · 800–830 |
| 200 in flight, journal only | 2,660–2,720 · 45–54 · 2,970–3,050 | 3,140–3,230 · 17–20 · 525–697 |
| lockstep, store | 5,770–5,780 · 5,380–7,050 · 5,350–5,670 | 3,330–3,420 · 1,134–1,142 · 1,020–1,483 |
| 200 in flight, store | 2,790–2,860 · 79–93 · 5,730–6,070 | 3,150–3,180 · 23–25 · 738–834 |
| 4 sessions lockstep, orders/s in all, journal only | 341–342 · 411–483 · 330–336 | 312–320 · 1,062–1,662 · 1,577–1,755 |
| 4 sessions lockstep, orders/s in all, store | 217–286 · 210–246 · 187–210 | 297–298 · 771–781 · 728–800 |

On the Mac a sync is about 3 ms and lockstep is bound by it, before and after;
with the store, `immediate` pays for the overlap (the store's sync and the
worker's contend at the device). In the container a sync is about 0.5–0.7 ms
(`immediate`, 200 in flight); before, a lockstep request took about 3 ms there
all the same, spent in the event thread's wait per request, which was not
traced further. The container shared the Mac with other work (another lane's
soak), so read its figures as ratios. Run it on the disk you deploy to.

Since then the journal's sync runs outside the journal's mutex. Measured on
2026-12-28 in the same kind of container, orders/s in all, three interleaved
rounds, before is `c325840` and after `aae0156`:

| | before | after |
|---|---|---|
| 4 sessions lockstep, store | 1,001 · 796 · 992 | 1,447 · 1,549 · 1,428 |
| 4 sessions lockstep, journal only | 1,417 · 1,353 · 1,760 | 2,124 · 2,459 · 2,313 |
| one pipelined session, journal only | 31,000 · 31,000 · 77,000 | 25,000 · 25,000 · 21,000 |

With the store, the four sessions' p99 fell from 27-36 ms to about 6 ms. One
lockstep session showed no clear change. One pipelined session was slower after
in every round, with a spread before too wide to say by how much.

Numbering in journal order (lane reports) did not move these figures beyond the
spread of three interleaved runs before and after it on the Mac, which was not
idle: lockstep with the store 4,900-5,680 before and 4,760-5,510 after; 200 in
flight with it 56-80 before and 53-65 after. The boot replays the journal with
its events on and reads the whole store: with 240,000 records (a checkpoint cuts
the journal at 250,000) and 720,000 reports (145 MB) that took about 70 ms on
the same Mac with the files in cache, 25 ms of it the replay every boot makes.
Making a new store from that journal took 150-310 ms, and holds every report it
makes in memory until the replay ends.

**Retention.** One file per trading session; the engine never trims or rotates
it. Rotate between sessions with the engine stopped: move the file to your
archive and start again, and an empty store is created. Keep archives as long
as your records policy requires: each holds every report the port sent.

<!-- runbook-smoke: skip — the rotation is shown, not run: the smoke run keeps one engine -->
```text
kill -TERM "$(cat /var/lib/orderengine/engine.pid)"     # wait for "Shutdown complete."
mv /var/lib/orderengine/reports.store /archive/reports-$(date -u +%F).store
# start as before, with --report-store /var/lib/orderengine/reports.store
```

**Watching it.** `/metrics` carries `gatewayReportsStored` (every report in
the store), `gatewayReportStoreBytes`, `gatewayReportStoreFailed` (1: the store
stopped taking reports), `gatewayResumesServed`, `gatewayReportsReplayed` and
`gatewayDropCopySessions` (connected now). The boot log names the store and
how many reports it holds.

```bash
stdbuf -oL OrderEngine --threads 2 --symbols 2 --port 8080 \
    --journal /var/lib/orderengine/journal.wal --config /etc/orderengine/engine.conf \
    --report-store /var/lib/orderengine/reports.store \
    > /var/lib/orderengine/engine.log 2>&1 &
echo $! > /var/lib/orderengine/engine.pid
curl -sf --retry 50 --retry-delay 1 --retry-connrefused http://127.0.0.1:8080/readyz
grep -F "[Gateway] Report store /var/lib/orderengine/reports.store" /var/lib/orderengine/engine.log
curl -sf -H "Authorization: Bearer $OB_ADMIN_TOKEN" http://127.0.0.1:8080/metrics \
    | grep -F '"gatewayReportStoreFailed":0'
kill -TERM "$(cat /var/lib/orderengine/engine.pid)"
while kill -0 "$(cat /var/lib/orderengine/engine.pid)" 2>/dev/null; do sleep 0.2; done
```

**When the disk fills.** A write or sync the store cannot make is cut back to
its last whole record and logged as `report_store_failed`;
`gatewayReportStoreFailed` turns 1. From then on every report is withheld (a
client never sees one the store does not hold) and every request on the order
port is refused with "report store failed; restart required", as a halted
journal refuses them. Free space, stop the engine and start it: the store
reopens, a torn tail from a crash is cut (`report_store_torn_tail`) and
the reports withheld in between are made again from the journal, with the
numbers they would have had. The book and the journal are not affected.
`gatewayReportsWithheld` counts them; it rises too when the journal refuses a
write. `gatewayReportsUndelivered` counts reports whose participant had no
session: with the store on they wait for its resume, without it they are lost.

**When its file is removed or replaced.** The store fails the same way, within a
second, orders or none: `report_store_failed` with `"operation":"find"`,
and every request refused. No checkpoint is written from then on, the one at
shutdown included, so the journal keeps every record whose reports the lost file
may be the only place for. **Do not stop the engine yet:** the open file still has
the reports of earlier checkpoints, and only while the process lives.

1. Put the file back under its name: from where it was moved to, or on Linux
   copy `/proc/PID/fd/N` (`fd` in the log line) there. Move away whatever took its
   place first.
2. Restart. The boot makes the reports withheld meanwhile again from the journal,
   each with its number.

If it cannot be put back, start without a file. Beside a journal that no checkpoint
has ever shortened (no clean stop, no size limit reached since it was new) the new
store gets every report again, with the numbers they had. Beside any other, the
reports stored before are gone, and the streams start at 1: each client resumes
from 0 and takes its open orders from its own records.

**After a crash.** With a journal, a stream is a function of it: a participant's
reports in the order of the records that caused them. A refusal the engine
decides after its Ack (post-only, FOK, a cancel of an unknown order) changes no
book and gets a small `Outcome` record of its own, so the journal grows by one
record for each. A report's timestamp is its record's. The boot replays the
journal and stores every report a crash kept from the store, once and with its
number, before the order port opens; the boot log's report store line then says
"N of them made again from the journal". Reports are never dropped on a full
queue in this mode: the queue spills to memory.

Keep a store with its journal, and archive or restore them together. Where they
do not belong together the boot does not guess: it logs
`report_store_marked_at_journal_end` with the reason, adds nothing, and numbers
on from what the store holds. That happens once for a store written before this
build (`the store has no mark`), and for a journal that was replaced: one that ends
before its store, or that is not the one the store followed (`the store's reports
are another journal's`). A journal gets a number of its own when it is new, keeps it
through every checkpoint and copy, and the store names it. If the wrong journal was
put there by mistake, stop, and put back both files from before that boot.
A new, empty store beside a whole journal gets every report from the first
record; beside a checkpointed one (the rotation above) its streams start at 1
from there.

**What can still be lost.** The unstored reports of a crash under an older build;
those of a store deleted after a checkpoint (above); and nothing notices a journal
replaced by a copy of itself that went on by itself, or by one that no checkpoint
has rewritten since a build from before journals had numbers, once it has grown past
the store's last mark. A store with
a damaged record that has whole records after it refuses to boot, naming the
record; so does a store written by a build with another report layout.

---

## 9. Incident quick reference

| Symptom | Where to look | Action |
|---|---|---|
| Process exits at start | The `FATAL` line on stderr | Each names its cause and the fix: §3 for flags and config, §8 for the order port, §7 for the journal |
| An acked order is not on `/book` | The execution reports the client received | A reject decided while matching still answers Ack; the outcome follows as an `OrderUpdateNotification` (§8) |
| `OrderEngine` probes refused for a long time after a restart | Journal size, `--report-store` and `--itch-store` size | Replay runs before the admin port opens, and so does a check of every record in both stores; check `JournalReplayCLI --stats` on a copy. A build without the CRC instructions makes it over 50 times slower (`docs/BUILD.md`; configure warns) |
| `[Journal] HALTED: ... failed`, every request answered `JournalHalted` | Disk space, I/O errors | §7 "Write failures": fix the disk and restart |
| `[Disk] LOW: ...` | `df -h` on the directory it names | §7 "Before the disk fills": free space before it is full |
| `[Journal] REFUSING TO APPEND` | The repair line in the message | §7; keep a copy of the file before truncating |
| Clients cannot connect, or their TLS handshake fails | stunnel's log; `openssl s_client -connect HOST:9443` | §8, "TLS on the order port": the sidecar down, a certificate expired or not naming the host clients dial, or mTLS on without a client certificate |
| Compose: `engine-primary` restarting after an upgrade: `not writable by this process (uid 10002`, `opening it for writing failed`, or `cannot open credentials file: ... (Permission denied)` | Who owns the volume and the file | The engine is no longer root: the one-time `chown` of §11, "The engine's user" |
| Every client refused at the TLS handshake, stunnel's log says `CRL has expired` | `openssl crl -in client-ca.crl -noout -nextupdate` | Make a new list and `SIGHUP` (§8, "Revoke a certificate") |
| Compose: 9443 and 8443 refuse connections, `tls-sidecar` restarting | `docker compose logs tls-sidecar`: `Permission denied` on `server.key` | The key must be readable by uid 10001 (§8, "Who owns the key") |
| Webhook alerts never arrive | Startup `[Alert]` line | Only `http://` is delivered; check the sidecar |
| A client keeps trading after a kill message | Nothing is wrong | The kill is a one-shot cancel, not a halt (§8). `POST /controls?block=N` keeps it out (§4) |
| Every order is refused `kill switch active` | `GET /controls` | An operator halted or blocked it: release it once the cause is gone (§4) |
| An ITCH subscriber stays behind a gap | Its retransmission requests, `itchRequestsThrottled` | No `--itch-retransmit-port` or `--itch-request-port` means no recovery; a UDP request for a range not held gets no answer; an End of Session (`Z`) answer means the rest of the range is gone, and the books wait for their resync markers (§8, "ITCH market-data feed") |
| `[ITCH] HALTED:` on stderr, `itchHalted` 1 on `/metrics` | The `--itch-seq-file` directory | Fix it and restart; the feed sends nothing until then (§8) |
| Every request answered "report store failed; restart required", `gatewayReportStoreFailed` 1 | `report_store_failed` in the log, the `--report-store` disk | `"operation":"find"`: its file was removed or replaced; do not stop the engine, put it back first (§8, "When its file is removed"). Otherwise free space and restart; the boot makes the reports withheld meanwhile again from the journal (§8, "Report streams") |
| A client's resume answered "beyond the end of participant N's stream" | Whether the store was rotated or replaced | Streams restart at 1 after a rotation: the client resumes from 0 (§8) |
| The primary's host is gone and there is a standby | — | §10, "Failover": make sure the old primary is dead first |
| `/readyz` 503 `no_quorum` | Two of three nodes are gone or cut off | §10, "A lost quorum": bring one back |
| Exit code 1 after a `SIGTERM`, `[Engine] FATAL: a worker or the report store did not finish` or `the last checkpoint or what follows it did not finish` | The journal's disk, the report store's | §5: no final checkpoint was written; fix the disk and start again, the journal is replayed |
| `[Worker] STALLED:`, `[ReportStore] STALLED:` or `[Checkpoint] STALLED:` | The disks it writes to | §5, "Something is stuck" |
| Exit code 75 | An old primary heard of a newer one | Start it again (§10) |
| `replicationConnected` 0, or `replicationLastAckAgeSeconds` climbing | `lastRefusal` on `GET /replication`, both ends' logs, the replication sidecars | §10, "Watching the lag" |
| `[Replication] DEPOSED:` on stderr, `replicationHigherTermSeen` 1 | Which node was promoted | Stop this process at once: what it acknowledges is lost (§10) |

Trading behaviour (STP, the circuit breaker, auctions, order types) is in
[MatchingRules.md](./MatchingRules.md).

---

## 10. Replication

A node runs alone unless it is told otherwise, and then recovers by restarting
on its journal (§7). There are two ways to have more:

- **Three nodes, a quorum** (`--peers`): an acknowledged order is on two disks,
  and a promotion is safe whatever the old primary is doing. See "Three nodes: a
  quorum" below.
- **A pair** (`--standby-of`), which the rest of this section is about: a warm
  standby holds the same journal and the same books and can take over when an
  operator says so.

Three limits of the pair ([HighAvailability.md](HighAvailability.md) §5.1, §11):

- **It is asynchronous.** The primary acknowledges an order once its own disk
  has it. An order acknowledged and not yet shipped when the primary dies is
  lost. `replicationLagRecords` is how many that would be now.
- **A person promotes.** Nothing elects a primary, and nothing stops an old one.
- **Two nodes only**, one standby per primary.

The primary listens (`--replicate-listen`) and the standby connects
(`--standby-of`). The link itself has no encryption and no login, so both
addresses must be loopback, with the TLS sidecars below between the hosts, or
the node refuses to start.

Both nodes must run the same build and the same configuration. They compare a
hash of what decides admission and matching: every band, position limit, the
rate limit, the session schedule, the symbol count, the order pool's size, the
auction dwell, and the credentials' users and participant ids (not their
secrets). Each logs the hash and the lines under it at boot
(`[Replication]   ...`), so that a mismatch can be found with `diff`. The builds are not
compared: that is yours to check (`GET /version`). Give both a `--report-store`
or neither; that is not in the hash either.

`--role` / `OB_NODE_ROLE`, the flag of an earlier replication that was removed,
still refuses to boot. So does an unknown argument.

### TLS between the nodes

Whoever completes a handshake on this link reads every order. So the sidecars
(`deploy/tls/stunnel-replication-primary.conf`, `-standby.conf`) take only a
certificate that is signed by the cluster's own CA and names the other node.
Make that CA for this and nothing else; the one that signs participants'
certificates must not open this port. On the machine that keeps the CA's key:

<!-- runbook-smoke: skip — writes keys; ReplicationSidecarMtlsTest makes the same certificates and runs both files -->
```bash
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
    -keyout cluster-ca.key -out cluster-ca.crt -days 3650 -subj /CN=orderengine-cluster-ca
for node in node-a node-b; do
    printf 'subjectAltName=DNS:%s\nextendedKeyUsage=serverAuth,clientAuth\n' "$node" > "$node.ext"
    openssl req -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes \
        -keyout "$node.key" -out "$node.csr" -subj "/CN=$node"
    openssl x509 -req -in "$node.csr" -CA cluster-ca.crt -CAkey cluster-ca.key -CAcreateserial \
        -days 365 -extfile "$node.ext" -out "$node.crt"
done
```

Each host gets its own `node.crt` and `node.key` (0600, the sidecar's user, §8
"Who owns the key") and `cluster-ca.crt` in `/etc/stunnel/certs`, never
`cluster-ca.key`. In the files, set `checkHost` to the other node's name and, on
the standby, `connect` to the primary's host. Firewall 9444 to the other node.

### Setting up a standby

1. **Start the primary with** `--cluster-id venue-1 --node-id node-a
   --replicate-listen 127.0.0.1:9100`, and its sidecar. This takes a restart if
   it ran without them.
2. **Copy its files to the standby's host while it runs**, in this order: the
   journal, `<journal>.term`, then the report store. The order matters: a store
   that is ahead of its journal is handled, one behind it is not. Copy the
   credentials and the configuration too. Not `<journal>.promotions` and not the
   ITCH files.
3. **Start the standby** on the copies with `--cluster-id venue-1 --node-id
   node-b --standby-of 127.0.0.1:9100` and the primary's other flags, the same
   `--itch-session` included: each term's feed is a session of its own (§8).
4. **Check it**: `GET /replication` on the standby says `"connected":true` and,
   within seconds, `"lagRecords":0`.

<!-- runbook-smoke: skip — needs two hosts; scripts/standby_failover.sh makes a standby this way from a running primary -->
```bash
# on the standby's host
cd /var/lib/orderengine
for f in journal.wal journal.wal.term reports.store; do scp primary:/var/lib/orderengine/$f $f; done
OrderEngine --threads 2 --symbols 2 --config /etc/orderengine/engine.conf \
    --journal /var/lib/orderengine/journal.wal --report-store /var/lib/orderengine/reports.store \
    --cluster-id venue-1 --node-id node-b --standby-of 127.0.0.1:9100
curl -s -H "Authorization: Bearer $OB_ADMIN_TOKEN" http://127.0.0.1:8080/replication
```

A standby opens no order port, runs no timer and publishes nothing. From its
first start `<journal>.standby` marks its journal: without `--standby-of` that
journal is refused until the node is promoted, so a lost flag cannot make a
second primary.

A handshake that is refused changes nothing on either side. `lastRefusal` and
both logs give both values:

| Refused for | Do |
|---|---|
| Another cluster or journal format | Fix `--cluster-id`; run the same build on both |
| Another configuration hash | `diff` the `[Replication]   ` lines of the two logs |
| A journal that is not a prefix of the primary's, or another term | This is not a copy of that primary: move the files away and copy again (step 2) |

### Watching the lag

`GET /replication` on either node, and on `/metrics` and `/prometheus`:

| Gauge | Meaning | Alert when |
|---|---|---|
| `replicationRole` | 1 primary, 2 standby | It changes |
| `replicationConnected` | The other node is attached | 0 for a minute |
| `replicationLagRecords`, `replicationLagBytes` | On the primary: durable here and not acknowledged by the standby, so what a failover now would lose. On a standby: what it knows it has not applied | It stays above your normal |
| `replicationLastAckAgeSeconds` | Since the last acknowledgement; since the start when there was none | Above 10 |
| `replicationHigherTermSeen` | Another node was promoted over this one | 1: stop this process |

Alert on the primary's gauges. A standby that is cut off cannot know how far
behind it is. A disconnected standby reconnects by itself and catches up from
its last record.

### A standby that has stopped

`[Standby] STOPPED after record N: ...` in its log, and the same text in
`lastRefusal`: it takes nothing more and refuses to be promoted. You have **no
standby** until it is made again.

| Reason | Do |
|---|---|
| The books refuse a record, or the reports are not the stored ones | The two nodes differ. Keep its files, check that both run the same build (`GET /version`), and set it up again from a copy |
| The journal or the report store cannot be written | Free the disk and restart it: it goes on from its last record |
| The journal's file was removed or replaced | Seen within about a second, records or none. Before you stop it, find the file it has open (§7, "Write failures"). Stop it, put that file back under its name, and start it: it goes on from its last record. If the file is gone, set the node up again: a standby from a copy, a replica or witness on an empty disk ("A node that was down for long, or lost its disk") |

A replica of a quorum and a witness stop in the same way, with the reason in
`lastRefusal`. Each looks between two attempts to reach its peers, so with both
hosts unreachable it can take some seconds longer. The other two nodes go on, and
the next loss stops the venue. A node that replaces its own file, at a checkpoint or
with the primary's files (exit code 75), does not count as this.

### Failover

**1. Kill the old primary, and make sure it stays dead.** Power off its host, or
`kill -9` the process and stop whatever restarts it (`systemctl stop`, `docker
compose stop engine-primary`). If you cannot reach the host, power it off
through its management interface or cut its network at the switch.

This comes first because nothing else prevents two primaries. An old primary
that is only unreachable to *you* may still be reachable to clients: it goes on
acknowledging orders and publishing trades that the new primary does not have,
and there is no way to merge the two books afterwards. The standby cannot tell a
dead primary from a cut cable, so it takes your word for it. It does refuse
while the old primary is still connected to it.

**2. Note what is lost.** On the standby, `ackedIndex` of `GET /replication` is
the last record it holds. If the old primary's disk is readable, every record
past that index in its journal was acknowledged or in flight, and is not on the
new primary: keep that journal, it is the only list of them
(`JournalReplayCLI --journal COPY --tail N`, on a copy).

**3. Promote.** The body is the confirmation, word for word:

<!-- runbook-smoke: skip — there is no standby in the smoke run; AdminPromoteTest and scripts/standby_failover.sh send this -->
```bash
curl -s -H "Authorization: Bearer $OB_ADMIN_TOKEN" -d 'old primary is dead' \
    http://127.0.0.1:8080/promote          # {"promoted":true,"term":2}
curl -s http://127.0.0.1:8080/readyz       # {"status":"ready"}
```

| Answer | Meaning |
|---|---|
| 200 | It is the primary, under a new term, and its order port is open |
| 400 | The body is not the phrase |
| 401, 403 | No valid token; or the port runs without one (`--admin-no-auth`), which never promotes |
| 409 | Not a standby, or the old primary is still connected. A host that lost power is noticed within 10 seconds: ask again |
| 500 | A step failed and the body says which. Fix it and ask again: it goes on where it stopped |

Each request that carries the token is written to `<journal>.promotions`, synced
before anything happens, and to stderr. If that file cannot be written the node
is not promoted.

**4. Take `--standby-of` away** from the new primary's unit file or environment
now. With it, the node's next start is as a standby again. Leave
`--replicate-listen` set on both nodes: a standby opens it once promoted.

**5. Send the clients over.** Each logs in on the new primary and resumes after
its last report (§8, "Report streams"). One that holds reports past the new
primary's stream is told so ("beyond the end of participant N's stream (M)"):
those were about lost records. It must discard its reports after M, resume from
M, and take its open orders from what follows. Without a report store, clients
ask for their orders again.

### Rebuilding the old primary

It comes back as the new primary's standby, never as it was: its journal may
hold records the new primary does not, and it is refused if it tries.

1. Do not start it. Move its journal, `.term` and report store to an archive
   directory: step 2 above needs them, and so may an auditor.
2. Follow "Setting up a standby" with the roles exchanged: the new primary has
   `--replicate-listen`, the old one gets copies of its files and `--standby-of`.
3. To have the first node trade again, fail over once more in a quiet period:
   stop the clients, wait for `lagRecords` 0 on the primary, stop it with
   `SIGTERM`, and promote.

If the old primary did start again on its own journal, stop it. It takes orders
under the old term, and nobody will keep them. If the new primary's standby link
reaches it, it logs `[Replication] DEPOSED`.

### Changing the configuration

A reload that changes the hash is refused while a standby is attached (§6). In a
maintenance window: stop the standby, change the primary, change the standby's
files the same way, start it again. It reconnects if the hashes agree.

### With compose

`docker compose --profile standby up -d` adds a standby, the two replication
sidecars and a TLS sidecar for the standby's order port (9543; admin 8543). Its
`standby-seed` makes the copy of step 2 once. Both nodes are on one host, so
this is for rehearsing the procedure; it does not survive the host. In `.env`,
beside what §11 needs:

<!-- runbook-smoke: skip — a compose .env file, not a command -->
```text
OB_CLUSTER_ID=venue-1
OB_NODE_ID=node-a
OB_REPLICATE_LISTEN=127.0.0.1:9100
OB_REPL_CERT_DIR_A=/etc/orderengine/cluster/node-a
OB_REPL_CERT_DIR_B=/etc/orderengine/cluster/node-b
```

Fail over with `docker compose stop engine-primary` (a `kill` is undone by its
restart policy), the `POST` above to `https://localhost:8543/promote`, and then
`OB_STANDBY_OF=` (empty) in `.env`.
`scripts/compose_standby_smoke.sh` does this with throwaway certificates; CI runs it.

### Three nodes: a quorum

With `--peers` an order is acknowledged once it is on the disks of two nodes of
three. Losing any one disk then loses no acknowledged order, and a primary that
is only cut off or stuck cannot go on acknowledging: a promotion wins a vote, and
the vote takes the old primary's quorum away. Answers, execution reports, drop
copies and market data all wait for the second disk. A person still promotes.

Every node lists the **other** two, and where it reaches them:

<!-- runbook-smoke: skip — three nodes; scripts/quorum_rehearsal.py and scripts/chaos_ha.sh start them with these flags -->
```bash
# node-a; the others differ in --node-id and --peers. $REST: §3's flags.
OrderEngine $REST --journal /var/lib/orderengine/journal.wal \
    --report-store /var/lib/orderengine/reports.store \
    --cluster-id venue-1 --node-id node-a --replicate-listen 127.0.0.1:9100 \
    --peers node-b=127.0.0.1:9101,node-c=127.0.0.1:9102
# node-c, if it is a witness: --journal-only in place of --report-store
```

- **Every start is a replica's**, the last primary's too and a new cluster's
  first. Nothing trades until one node is promoted. `<journal>.standby` marks the
  journal for good: a node of a quorum does not start without `--peers`.
- **The third node is an engine or a witness.** A witness (`--journal-only`)
  keeps the journal and votes. It has no books and no order port and never trades,
  but takes the same configuration, for the hash. With one, a failover can take
  two promotions ("The witness has the longest journal" below). Its journal is never
  checkpointed and grows until you replace the node ("A node that was down for long,
  or lost its disk").
- **`--peers` needs `--report-store`** (but on a witness), an even number of
  peers, and excludes `--standby-of`.
- **Start it again on exit code 75.** That is an old primary that heard of a
  newer one, or a replica that has just taken the primary's files (below): it ends
  at once and comes back as a replica. Under systemd,
  `Restart=on-failure` does it.
- **Links.** The addresses must be loopback, with
  `deploy/tls/stunnel-replication-quorum.conf` on each host: one sidecar that
  takes the two peers in on 9444 and dials each by name. Make a third
  certificate, for `node-c`, as in "TLS between the nodes".

`GET /replication` says `"role"` (`primary`, `replica`, `witness`, `leading-witness` while
nobody trades, or `deposed` in the moment before exit 75), `term`, `durableIndex` (on this disk),
`committedIndex` (on a quorum's), and each peer with `connected` and, on the
primary, `ackedIndex`. The gauges below are there too. `replicationConnected` is 1
with either peer, so alert on `peers` when one is missing: the next loss stops
the venue.

#### Promotion

`POST /promote` with the token and no body. The old primary may be dead, alive,
stuck or cut off; you need not know which.

<!-- runbook-smoke: skip — three nodes; scripts/quorum_rehearsal.py sends this -->
```bash
curl -s -X POST -H "Authorization: Bearer $OB_ADMIN_TOKEN" http://127.0.0.1:8080/promote
```

| Answer | Do |
|---|---|
| 200 | It is the primary of the term it names, and its order port is open |
| 500 `elected in term T, but no quorum has record N yet ... ask again` | It won and waits for a second disk. Ask again |
| 500 `not elected in term T; ...` with `its journal ends at ...: what it lacks may be committed` | Another node has more. Promote that one. If that is the witness, see "The witness has the longest journal" |
| 500 `not elected in term T; ...` with `said nothing`, or no node named | It did not hear from a second node: "A lost quorum" |
| 409 | It is the primary already, or a witness that leads already |

**A promotion that fails still deposes a running primary**, which hears of the
newer term and exits 75. So promote to replace a primary, never to try it out. To
move it on purpose, stop the primary with `SIGTERM`, then promote another engine,
then start the first again. Asking a replica under load instead mostly fails: it
is always a few records behind the one it wants to replace.

#### A lost quorum

With two of three nodes gone or cut off, `/readyz` on the primary answers 503
`{"status":"no_quorum"}`, `gatewayCommitStalledMs` rises, and orders are taken and
not answered (256 for each session, then the port stops reading it). Nothing is
lost and nothing is told. **Bring one node back.** The waiting orders are then
acknowledged and nobody has to be promoted.

Do not take `--peers` away to go on alone: that can lose acknowledged orders. A node
on an empty disk does not make up the number. If two disks
are gone for good, what the third has is all there is; it may lack the last
orders the other two acknowledged. Going on from it is a new cluster: copy its
files, start all three on the copies under another `--cluster-id`, and tell the
participants.

#### The witness has the longest journal

An order is acknowledged once the primary and the **faster** of the other two have
it, and that is often the witness. If the primary is then lost, the other engine
lacks that order and is refused: `node-c: its journal ends at ...: what it lacks
may be committed`, where node-c is the witness. Two promotions then take the place
of one. The old primary is not needed, nor its disk.

1. **Promote the witness**, and only after that refusal: beside a primary that
   trades, it would take over and stop the venue. `POST /promote` on its admin port answers
   `{"promoted":true,"term":T,"trading":false,...}`. It now leads only to hand its
   records on. **Nobody trades yet**: it has no order port, `/replication` says
   `"role":"leading-witness"` and its `/readyz` stays 503
   `{"status":"witness_leads_nobody_trades"}`.
2. **Wait** until the engine's `durableIndex` is the witness's, on `/replication` of
   both. That takes as long as sending what it lacks.
3. **Promote the engine**, as in "Promotion". The witness votes for it and is a
   replica again, without a restart. The venue trades once this answers 200.

Asked too early, the engine is refused again and the witness gives way all the
same: start over at step 1. Do not leave it at step 1: a witness that leads is a
venue that is down.

If the old primary is back before you began, promoting it is one step, and as
good. Three engines do not have this case: the one with the longest journal can
itself be promoted.

#### One address for clients

Clients should know one address, that of whichever node trades.
`deploy/ha/keepalived.conf` gives it to the node whose `/readyz` answers 200, with
`deploy/ha/check_primary.sh`; install both in `/etc/keepalived/` on each engine's
host (not the witness's), change the addresses, and allow VRRP (IP protocol 112)
between the two. It chooses nothing: you promote, and the address follows. Before a
promotion nobody has it.

- The order port's TLS sidecar must accept on every address (`accept = 0.0.0.0:9443`,
  as shipped), not on the floating one, which is not there yet when it starts. On a
  node that does not trade it finds no order port behind it and closes the connection.
- `--itch-retransmit-bind`, `--itch-request-bind` and `--itch-snapshot-bind` likewise,
  so that subscribers find the new primary's services at the same address.
- A connection to the old primary may stay open and silent, if its host died. A client
  that hears nothing for a few seconds (send a heartbeat, `include/TcpGateway.h`) must
  hang up and connect again.
- A primary that is cut off from the other nodes but not from clients keeps the
  address until an order waits a second for its quorum. It acknowledges nothing in
  that time.

`scripts/floating_address_test.py` runs that file on three containers: a promotion, a
dead host, one that comes back, and one that freezes and wakes up.

#### What a client does after a failover

It connects to the same address, logs in, and resumes each participant's reports after
the last it processed (§8, "Report streams"): the numbers are the same on every node.
What was acknowledged stands. For a new order that was **not answered**:

1. **Remember the term.** The Ack of a login carries the primary's term in its
   `sequenceId` (0 on a node that does not replicate). Keep, with each order in flight,
   the term it was sent under.
2. **If the new login's term is higher**, read the reports to the number the resume's
   Ack names. If one names the order, that is what became of it. If none does, the order
   does not exist and never will: send it again, under the same id.
3. **If the term is the same**, it is the same primary and the order may still be on its
   way. Do not send it again; wait for its report, or cancel it by id.

Sending an order again without this can execute it twice: a second use of an id is
refused only while the first order rests in the book.

#### A node that was down for long, or lost its disk

**Down for long.** Start it. If the primary's checkpoints have dropped what it lacks,
it takes the primary's journal and report store in place of its own, says so on
stderr, and ends with exit code 75, as a deposed primary does. Its supervisor starts
it again and it goes on from there. Nothing is to be copied. The host needs room for
both sets of files at once. A connection that breaks begins the copy again; the
node's own files are untouched until the last byte is synced and checked.

**A lost disk, or a new host.** Start the node with the flags the old one had, the
same node id, certificate name and address, and an empty data directory:

1. **Make sure the old process is stopped and stays so.** Two processes with one
   node id could vote twice.
2. **Leave the other two nodes running.** The new one gives no vote and counts for
   nothing until both have answered it and it has all that the primary has. Until
   then `/replication` says `"diskWasEmpty":true`, and `lastRefusal` which node it
   still waits for. **Another node lost in that time stops the venue**: no quorum is
   left, and orders wait.
3. It takes the primary's files if need be (exit code 75, start it again).
   `diskWasEmpty` goes away and `durableIndex` catches up. Then it is a full member.

- **Replace one disk at a time.** Two empty ones do not make up for each other: see
  "A lost quorum".
- **Do not remove `<journal>.blank`.** It is what keeps an empty node from electing
  one that lacks acknowledged orders.
- **Remove all of a node's files or none.** With its journal gone and `<journal>.term`
  left, it looks like a node that never had a record, and votes at once.
- A **witness's journal** is never checkpointed. To shorten it, replace the witness this
  way, with its data directory moved aside, while both engines are up.
- **A new cluster** starts the same way: three empty nodes. Its first promotion needs all
  three up; before that it answers `not elected` or `this node's disk is empty`.
- **Upgrade all three nodes** before you rely on any of this. A node of an earlier version
  does not answer an empty one, and does not take files.

#### From a phase 1 pair to a quorum

This takes the venue down once, for as long as a restart and a promotion take.

1. Wait for `"lagRecords":0`, stop the primary with `SIGTERM`, then the standby.
2. Copy the primary's journal, then `.term`, to both other hosts, and its report
   store to the other engine. Move the standby's own files away first.
3. Install the sidecar file above on all three. Replace `--standby-of` with
   `--peers` on both engines, and start all three.
4. Promote the old primary. Clients log in and resume as after any restart.

The way back: stop all three, and on the last primary remove `<journal>.standby`
before a start without `--peers`. Do it on one node only.

#### Rehearsing the quorum

`scripts/quorum_rehearsal.py` does the move, a planned promotion, a lost quorum, a
replaced witness and a hung primary on one machine in about ten seconds.
`scripts/chaos_ha.sh` puts three nodes under load for five minutes and kills,
stops, cuts off and slows them, and stalls their disks, in an order given by
`SEED`; then it checks all that any client was told against every node's files, and
every node's own trace against the protocol's specification. The clients send kill
switches too: what rested must have ended before the client's next order. CI runs both on
every push, with two more minutes on journals so small that nodes need the primary's
files, and an hour of new seeds each night. `scripts/chaos_ha.sh regress`
reruns the seeds that found a bug. The second line of each summary, `WITNESS
AHEAD`, says how many failovers needed the two promotions of "The witness has the
longest journal". A failover that promotes nobody fails the run.

<!-- runbook-smoke: skip — minutes of load, and needs ChaosHarness, which the smoke does not build -->
```bash
scripts/quorum_rehearsal.py build/OrderEngine
scripts/chaos_ha.sh                              # the checker's self-test, a pair that must fail, five minutes
SEED=7 scripts/chaos_ha.sh run --engines 3       # another order of faults, no witness
```

### Rehearsing the pair

`scripts/standby_failover.sh` does all of this on one machine with real binaries
under load: a standby made from a copy of a running primary, `kill -9`, promotion,
every client resuming, the old primary rebuilt. It fails unless the orders that
were acknowledged and lost are exactly those past the standby's last record. CI
runs it (the job "Standby failover").

<!-- runbook-smoke: skip — two minutes of load, and needs FailoverHarness, which the smoke does not build -->
```bash
scripts/standby_failover.sh             # both runs, then the self-test
scripts/standby_failover.sh failover --rate 1000 --load-sec 20
```

---

## 11. Deployment templates

### systemd

<!-- runbook-smoke: skip — a unit file for systemd, not a command -->
```ini
[Unit]
Description=Order Matching Engine
After=network.target

[Service]
Type=simple
Environment=OB_ADMIN_TOKEN=<token>
Environment=OB_PARTICIPANT_CREDENTIALS=/etc/orderengine/participants.conf
ExecStart=/usr/bin/stdbuf -oL /opt/orderengine/OrderEngine --threads 4 --symbols 4 --port 8080 --config /etc/orderengine/engine.conf --journal /var/lib/orderengine/journal.wal
Restart=on-failure
RestartSec=5
LimitNOFILE=65536
LimitMEMLOCK=infinity

[Install]
WantedBy=multi-user.target
```

`systemctl stop` sends `SIGTERM`, which is the clean shutdown in §5.

### Docker

The image (`Dockerfile`) runs `OrderEngine --threads 4 --port 8080 --symbols 4`
and sets `OB_CONFIG_PATH=/app/config/engine.conf` (a
copy of `config/engine.conf.example`: bands for symbols 0-3, position limits for
participants 100 and 101) and `OB_JOURNAL_PATH=/app/journal/engine.wal` on a
volume. Run by itself it serves neither port outside the container, both being plaintext:
`docker exec NAME curl -s localhost:8080/health` answers, a published 8080 does not unless
`OB_ADMIN_BIND=0.0.0.0` is set, as a k8s `httpGet` probe needs. Images before 2026-12-30 set it
themselves. `docker-compose.yml` uses `/app/journal/primary.wal`, mounts
`OB_ENGINE_CONFIG` (default `config/engine.conf.example`) over the image's
config, and publishes two ports, both TLS. Its `tls-sidecar` service runs
`deploy/tls` in the engine's network namespace, where the engine's own ports
stay on `127.0.0.1` in plaintext, unpublished:

| Published | Serves | In front of |
|---|---|---|
| 9443, every interface | Order entry (§8, "TLS on the order port") | `127.0.0.1:9001` |
| 8443, the host's `127.0.0.1` | Admin HTTP (§4) | `127.0.0.1:8080` |

The ITCH feed (§8) is off. To turn it on, point `OB_ENGINE_CONFIG` at a copy of the
example with `itch_dest` set and `itch_seq_file` and `itch_store` under `/app/journal`, the
volume. A multicast `itch_dest` reaches the containers on the compose network; Docker's
bridge does not route it further, so a subscriber on another host needs a unicast
`itch_dest`, or an engine that runs on the host's own network.

It requires `OB_ADMIN_TOKEN`, `OB_PARTICIPANT_CREDENTIALS_FILE` and
`OB_TLS_CERT_DIR`: a directory with `server.crt` and `server.key`, the key
owned by uid 10001 (§8, "Who owns the key"). Every participant id in the credentials file
needs a position limit in that config, or the engine refuses to start (§3). Its
`md-subscriber` shares the engine's IPC namespace and reads the `orderbook_md`
segment the engine creates.

<!-- runbook-smoke: skip — needs a Docker daemon -->
```bash
OB_ADMIN_TOKEN=$(openssl rand -hex 32) \
OB_PARTICIPANT_CREDENTIALS_FILE=/etc/orderengine/participants.cred \
OB_TLS_CERT_DIR=/etc/orderengine/tls \
    docker compose up -d
curl -sf --cacert /etc/orderengine/tls/ca.crt https://localhost:8443/health
```

To scrape or administer it from another host, set `OB_ADMIN_PUBLISH` to the
address to listen on (`0.0.0.0` for all) and firewall 8443 to the hosts that
need it: past TLS only the bearer token guards it. The certificate must name
the host they dial, and Prometheus takes `scheme: https` and
`tls_config: {ca_file: ...}` in the job of §4. If the sidecar is down, the
admin port still answers inside:
`docker compose exec engine-primary curl -s http://localhost:8080/health`.

**The engine's user.** The image runs the engine as uid 10002, not root. The
journal's volume and the credentials file must belong to it. A new volume does;
**one written by an image from before this belongs to root, and the engine
refuses to start on it** (`not writable by this process (uid 10002`, or
`opening it for writing failed`), with nothing changed. Once, for each
deployment:

<!-- runbook-smoke: skip — for the compose deployment; scripts/compose_smoke.sh runs it -->
```bash
docker compose build && docker compose stop
docker compose run --rm --no-deps --user 0 --entrypoint chown engine-primary -R 10002:10002 /app/journal
sudo chown 10002 /etc/orderengine/participants.cred   # and keep it 600
docker compose up -d
```

With the `standby` profile, the same `chown` for `engine-standby`. For a
container started with `docker run`: `docker run --rm --user 0 --entrypoint
chown -v VOLUME:/app/journal IMAGE -R 10002:10002 /app/journal`. An older image
runs as root and still reads the volume, so going back needs nothing; coming
forward again needs the `chown` again. An unreadable credentials file refuses
too: `cannot open credentials file: ... (Permission denied)`.

**Upgrading a deployment that published 8080.** Before `docker compose up -d
--build`: give `server.key` to uid 10001, or the new sidecar does not start.
After it, `http://HOST:8080` is gone; point monitoring at `https://HOST:8443`
and set `OB_ADMIN_PUBLISH` if it runs on another host. Then change
`OB_ADMIN_TOKEN`: the old one crossed the network unencrypted.

`scripts/compose_smoke.sh` runs this deployment with a throwaway certificate and
credentials, trades through it, checks that `md-subscriber` heard the order and
what the network can reach, hears the ITCH feed over a restart and recovers it
from the re-request and snapshot ports; CI runs it (the job "Docker compose end
to end").

### Host tuning

Kernel isolation, IRQ affinity and CPU frequency settings are in
[OSTuning.md](./OSTuning.md). Its scripts need root on a real host with the NIC
in question:

<!-- runbook-smoke: skip — needs root on a physical host and a real NIC -->
```bash
sudo scripts/set_irq_affinity.sh <nic_dev> <housekeeping_mask>
sudo scripts/set_cpu_perf.sh
```

Clock sync is checked with your time daemon, for example `chronyc tracking`.
Sizing guidance is in [CapacityPlanning.md](./CapacityPlanning.md).

---

## 12. Soak

`scripts/soak_test.sh` runs `tools/SoakHarness`, which starts `OrderEngine`
the way §3, §5 and §8 do and keeps it under order flow for as long as asked:

- **The engine.** A journal, a report store, credentials for every
  participant (ids 100 up) and a drop copy (`audit:...:*:drop-copy`), the admin
  token in `OB_ADMIN_TOKEN`, a config with a band for every symbol, a position
  limit for every participant and the default rate limit, ITCH to a UDP port
  the harness drains with a sequence file, a store and a retransmission port,
  and a session schedule (below). 4 symbols and 2 workers unless told
  otherwise. Four loopback ports from `--port-base` (default 30200): the
  order port, the admin port, ITCH, its retransmission.
- **The flow.** One session per participant (4 by default), each sending its
  share of `--rate` (200 requests a second in all by default), one request at
  a time: passive limits (GTC; DAY with a schedule; GTD expiring within the
  run), aggressive limits, IOC and market orders, cancels and replaces of its
  own resting orders, at random-walking prices with power-law sizes. Every
  session resumes its own report stream from its login on; the drop copy
  resumes every participant's.
- **Restarts.** With `--restart-every-min K` it kill -9s the engine every K
  minutes under load and restarts it on the same files. Before the restart it
  replays a copy of the journal into a book of its own and reads a copy of the
  report store. Each client resumes after the last report it holds, takes the
  reports stored before the crash, then sets its orders to the replayed book.
  What the crash window lost (§8, "What can still be lost") is counted, not
  hidden.
- **Session schedule** (`--session-schedule auto`, the default): pre-open,
  open, closing auction and close at whole minutes inside the run, the close
  leaving time for the end checks. A run of a day or more closes at 23:58 UTC
  so that the next day's pre-open and open fall inside it; the market is then
  closed from 23:58 until the next day's pre-open (the start time of day plus
  11 minutes), so start a long run soon after 00:00 UTC. No phase fires on a
  UTC Saturday or Sunday, and the summary says when the run spans one. `off`
  runs without a schedule (and without DAY orders, which need one); an
  explicit `PRE,OPEN,CLOSE_AUCTION,CLOSE` is passed to the engine as it is.

### Running it

<!-- runbook-smoke: skip — runs for minutes and needs SoakHarness, which the smoke does not build -->
```bash
scripts/soak_test.sh short     # 6 min, kill -9 every 2 min, 10 s intervals; also ctest -L soak
scripts/soak_test.sh long      # 24 h 30 min, kill -9 every 4 h, 60 s intervals
scripts/soak_test.sh long --out /var/lib/orderengine-soak/run1 --rate 500 --port-base 30240
```

The same command runs on macOS and Linux. It builds `OrderEngine` and
`SoakHarness` in `$BUILD_DIR` (default `build/`), writes to
`soak_results/<mode>-<UTC time>/` unless `--out` names a new directory, and
exits 0 on PASS, 1 on FAIL and 2 when it could not run. Flags after the mode
override the preset: `--minutes`, `--rate`, `--participants`, `--symbols`,
`--threads`, `--interval` (seconds), `--warmup-min`, `--restart-every-min`
(0: none), `--session-schedule`, `--port-base`, `--seed`, `--max-resting`
(per participant; above it a participant only cancels and replaces).

**On a host, bare metal included.** The operator needs a Release build (CMake
and a C++20 compiler; liburing on Linux, so the journal takes its io_uring
path as it would in production), `--out` on the disk the journal will use in
production (§2), four free loopback ports, and room for the run: the report
store grows by one record a report and the ITCH store by 64 bytes a message,
neither ever trimmed, while checkpoints keep the journal under 64 MiB. Size
the disk from a short run's `series.csv` (`store_bytes` and
`itch_store_bytes` over `requests`) times the long run's requests. Nothing
else should load the host's disk or CPUs, or the latency series measures the
neighbours. Keep `summary.txt`, `series.csv`, `events.log` and `engine.log`,
and with them `uname -a`, the CPU and disk models, and the git SHA the build
reports on `/version`.

### What it writes

| File | Holds |
|---|---|
| `summary.txt` | `VERDICT: PASS` or `FAIL`, a `reason:` line per failed check and a `warning:` line per check not judged, then the run's counts and series ends, then the first five details of each failure |
| `series.csv` | One row per interval: time, engine life, a restart in the interval, the symbols' trading states, RSS, fds, threads, requests and answers, reports, the drop copy's count and lag, round-trip percentiles, journal, store and ITCH store bytes, live orders, every loss counter, resumes, reconnects, ITCH messages and gaps |
| `events.log` | Each boot, kill and catch-up, with its time |
| `engine.log` | The engine's stdout and stderr, across its restarts |
| `run/` | The journal, report store, ITCH files, credentials and config it ran on |

### What it checks

| Check | When | Fails the run when |
|---|---|---|
| Stream numbers | Every report, on every session | A participant's session or the drop copy sees any number but the last plus one (a gap or a duplicate), or a resume is refused |
| Drop copy | Every 1024th report of a participant | The drop copy's digest of that participant's reports differs from the participant's own |
| Loss counters | Each interval (`/metrics`, `/prometheus`) | `gatewayReportsDropped`, `gatewayReportsWithheld`, `gatewayReportStoreFailed`, `queueDropped`, `itchHalted`, `itchStoreFailed`, `journal_write_failures_total` or `gatewayBooksAwaitingResync` above 0. `rateLimited` and `backpressureRejected` are recorded, not judged: the client is told |
| After a kill -9 | Once every client has caught up | An acked order with no report is not in the journal; the replayed journal holds an order its owner was told had ended; the store holds fewer reports than a client did; the reports differ from `/book` |
| RSS | Each interval, per engine life, after `--warmup-min` | RSS less 4 bytes per stored report (the store's index, by design) grows faster than 64 MiB a day or a quarter of the life's first sample, whichever is larger. Judged only on a life that ran 10 min past its warm-up |
| Open fds, threads | The same | fds more than 4 above the life's first sample, or the thread count moving by more than 2 |
| Round trip | Each interval: p50, p99, p99.9 and max from request to answer | The median p50 of the last quarter of steady intervals (all symbols trading continuously, no restart, past warm-up) is over 4 times the first quarter's. p99 drift is a warning: a shared host moves it |
| Bytes per request | Each steady interval: journal, report store and ITCH store growth over requests | The last quarter's median is outside two thirds to one and a half times the first quarter's. Intervals in which a checkpoint shrank the journal are left out |
| End: book | Flow stopped, every stream still | The participants' resting orders, from their reports, differ from `/book` (10 levels a side, every symbol) |
| End: restart | `SIGTERM`, then a start on the same files | The stop is not clean (exit 0), or `/book` after the restart differs from before it |
| End: resume from 0 | Each participant, and the drop copy for each, on a new session | The stream read again from 0 differs, in count or digest, from the one seen live |
| End: drain | Each participant cancels every order its reports say rests | A cancel finds no order, the engine's fills differ from the reports', or `/book` is not empty afterwards |

The engine exiting by itself, or a request with no answer in 30 s, also fails
the run. The session phases are recorded, not judged: `series.csv`'s
`states`, and the summary's states seen, DAY orders cancelled by the close
and GTD expiries.

### Reading a result

`summary.txt` starts with the verdict and every reason for it. A `warning:`
is a check the run was too short to judge: a short run judges no footprint
and no drift. "Acked orders whose reports a crash lost" and "models corrected"
must be 0: any other count is a FAIL (`crash_lost_reports`). "Reports made again
from the journal" is how many the restarts stored that the kills had kept from
the store. Worth reading even on a PASS: the reconnect counts below. ITCH "numbers
missing" is UDP on loopback, which may drop under load, and is not judged.

### Results so far

| Run | Build | Outcome |
|---|---|---|
| 2026-12-24, planned for 24.5 h | dde8052, Linux container on an Apple laptop, 200 requests/s | **Cut short at 17.6 h, no verdict:** the laptop shut down. Until then 12.6 million requests, no error, no loss counter above 0, and four kill -9 restarts with no acked order's report lost. The end-of-run checks never ran |
| 2026-12-25, planned for 24.5 h | c325840, the same laptop, 100 requests/s, no session schedule | **Cut short at 11.0 h, no verdict:** the laptop's battery ran out. Until then 3.9 million requests, no error, no loss counter above 0, no ITCH gap, and two kill -9 restarts (order port ready in 0.3 and 0.4 s) with no acked order's report lost. RSS rose from 60 to 76 MB, no more than the report store's index needs (4 bytes a report). The container's clock jumped 13 h during the warm-up, and other tests on the laptop loaded it for a few minutes. The end-of-run checks never ran |
| 2026-12-28, planned for 24.5 h | 2e06b1d, the same laptop, 100 requests/s, no session schedule | **Cut short at 8.1 h, no verdict:** the container host was shut down, in order, for a reason not found. Until then 2.9 million requests, no error, and two kill -9 restarts (order port ready in 0.2 and 0.4 s) with no acked order's report lost. RSS rose from 58 to 70 MB. The end-of-run checks never ran |
| 2026-12-29, planned for 24.5 h | b8f60be, the same laptop, 100 requests/s, no session schedule | **Cut short at 21.6 h, no verdict:** the laptop went down with its battery empty. Until then 7.8 million requests, no error, no loss counter above 0, no ITCH gap, and five kill -9 restarts (order port ready in 0.3 to 1.3 s) with no acked order's report lost. RSS rose from 60 to 92 MB, about what the report store's index needs (4 bytes a report). The end-of-run checks never ran |

No run has reached 24 hours yet.

After the first shutdown a copy of the files was opened with `c325840`: it replayed
219,690 of 219,690 journal records and held 13,968,360 reports, with nothing
refused. That is one unplanned stop, not a power-cut test: what the clients had
last been told was not kept, so nothing was compared with it. A copy of the
second run's files recovered the same way: 9,376 of 9,376 records, 4,408,745
reports held, a clean stop after. A copy of the fourth run's files, opened on macOS
with a later build (8848892), replayed 132,908 of 132,908 records. It made one report
again from the journal, cancelled the 181 timed orders that had expired while the
laptop was off, stopped cleanly, and showed the same books after a second start.

**How long a restart takes** grows with the stores, because it reads and checks
every record in them. The first run's files (5.1 GB of reports, 1.0 GB of ITCH) took
3.1 to 3.6 s to an open order port in the same container. The run's own build
had no CRC instructions (docs/BUILD.md) and took 53.5 s. Reading the report
store alone takes 1.4 to 2.5 s there, so beyond this the disk's read speed
decides. The stores are never trimmed: size them for the restart you can accept.

### What the soak's clients do that yours must too

1. **Send something within every 60 seconds.** The order port closes a
   participant's session that has sent nothing for 60 s. A client with nothing
   to say sends a heartbeat frame (§8, "Heartbeats"); the soak's send one after
   20 s of silence. A drop copy only listens and is never closed for it, so
   "drop copy disconnects while the engine was up" should be 0.
2. **Drop reports that arrive before a resume's Ack.** A session hears its
   participant's live reports from its login on, and a drop copy every
   participant's. The replay that follows the Ack starts at the resume point
   and repeats them, so a client that applied them sees a gap, then
   duplicates. The summary counts the reports the soak's clients dropped.
3. **After a crash, resume first, then trust the stream.** With `--report-store`
   and a journal, a restart makes again every report the crash kept from the
   store, with its number, before the order port opens. An order sent and never
   answered is the one to ask about: a cancel of it, or the book, says whether
   it reached the journal.
