# Order Matching Engine — Project Overview

> **What this is.** A C++20 order matching engine: one binary, `OrderEngine`, that takes orders over TCP in its own binary protocol, matches them on per-symbol worker threads, journals them, and publishes an L2 feed to shared memory. It is a single node with no replication. It is **not production-ready**, and §9 and §10 list why.
>
> **What this document describes.** `main` at `71b332f`, the merge of this round's branch (`round8/integration`, pull request #1); "this branch" below means that branch. `a48cc27` has every fix lane of the round and its documentation; after it come one added test case, fixes to one test and to the TLA+ workflow found on the pull request (§11), and edits to this document. One engine source line changed after `a48cc27`: the print band's upper edge now saturates (§11). Every capability below says whether the shipped binary does it, which test fails if it stops doing it, and where the code is. Where nothing proves a sentence, it says "not verified"; where nothing measured a number, it says "not measured".
>
> **State of this branch, plainly.** The branch is merged to `main` (merge commit `71b332f`) and CI passed on the merge (§11). **One x86 benchmark run exists for this code, on a shared GitHub-hosted VM** (§5); nothing has been measured on bare metal, and nothing measures the shipped binary end to end. The full suite passes on macOS, and the Linux Release, TSan, fault-injection and ASan/UBSan lanes pass in a local container, all at `a48cc27` and all run by hand. CI then ran on the pull request: at `88b8e32` every job passed except one of two ThreadSanitizer runs, which timed out in one test; that test is fixed in the commit after (§11).

---

## 1. Summary

The engine's core is an O(1) price-level array (`FlatPriceMap`), intrusive order lists, lock-free MPSC queues feeding thread-per-symbol workers, a CRC-32 journal replayed on boot, a session and auction state machine, self-trade prevention, a volatility breaker that checks every continuous print, and per-participant authentication on the order port. With `--itch-dest` it publishes an ITCH 5.0 / MoldUDP64 feed with SoupBinTCP and standard UDP re-requests, an on-disk retransmission store, late-joiner snapshots and heartbeats. Around it sit library components that the binary does not switch on: pro-rata matching and market-maker roles, OCO links, hierarchical risk, fees, and a CAT trail. Those are tested as libraries and labelled as such below.

Compared with `main` before this round (`adc7b5b`), this branch **deleted** the second binary (`GatewayServer`), the FIX, OUCH and SBE codecs, the DPDK path, primary/backup replication, `JournalFollower`, `EpochStore`, LULD and wash-trade detection. Of the protocols, only the native binary protocol remains served. Replication was deleted rather than finished: it split the brain when a backup was merely slow, and a promoted backup kept applying the old primary's stream. Asking for a role (`--role`, `OB_NODE_ROLE`) now refuses to boot. <!-- claim:repl-refuses-role -->

### What the shipped binary does

"Yes" means `src/main.cpp` turns it on in `OrderEngine`. "Library" means the code exists and has tests, and nothing in the binary reaches it.

| Capability | In `OrderEngine` | Test that fails if it is false · code |
|---|---|---|
| Order entry, native binary protocol (V1 and V2 frames) over TCP | Yes, `--gateway-port` (default 9001) | `GatewayIntegrationTest`, `OrderEngineGatewayTest` · `src/TcpGateway.cpp`, `src/main.cpp` |
| Participant login and authorisation | Yes; refuses to boot without credentials unless `--no-participant-auth` | `GatewayLoginTest`, `GatewayRequiresCredentialsTest` · `include/ParticipantAuth.h` |
| Order ids scoped by participant | Yes | `GatewayParticipantIsolationTest` · `src/TcpGateway.cpp` |
| Execution reports (fills, engine cancels, post-ack rejects, amend outcomes) | Yes, a stop's election included (`Triggered`) | `GatewayExecutionReportTest` · `src/TcpGateway.cpp`, MatchingRules Rule 2.6 |
| Report streams: resume after a disconnect, a reap or a restart; drop copy | Resume only with `--report-store`; a drop-copy credential works without it, live only | `GatewayReportReplayTest`, `OrderEngineDropCopyTest`, `ReportStoreTest` · `include/ReportStore.h`, `src/TcpGateway.cpp` |
| Ack only after the order's journal entry is synced | Yes, with `--journal`, synced in groups or one by one (`--journal-sync`) | `GatewayJournalRestartTest`, `CrashRecoveryE2ETest`, `GatewayPipelineTest` · `src/TcpGateway.cpp` (`releaseAnswers`), `src/main.cpp` |
| Reports and market data only after the entry behind them is synced | Yes | `GatewayExecutionReportTest` (`durable`), `JournalRecordBeforeEventTest` · `src/TcpGateway.cpp` |
| Journal replay on boot; any refused entry stops the boot | Yes | `EngineReplaysJournalTest`, `ReplayRefusedEntryTest` · `include/JournalBoot.h` |
| Checkpoint that restores the complete matching state | Yes (size trigger, compiled-in triggers, shutdown) | `CheckpointEquivalenceTest`, `CheckpointCompleteStateTest` · `src/MatchingEngine.cpp` |
| A halted journal freezes every book | Yes | `JournalHaltFreezeTest` · MatchingRules Rule 2.7 |
| Price band per symbol, required at boot | Yes, unless `--no-price-band` | `EngineRequiresControlsTest`, `PriceRangeTest` · `include/ConfigValidator.h` |
| Position limit per participant, required at boot | Yes, unless `--no-risk-limits` | `EngineRequiresControlsTest` · `src/main.cpp` |
| Volatility breaker on every continuous print | Yes, fixed threshold (no setter is called) | `PrintBandTest`, `VolatilityBreakerTest` · `src/OrderBook.cpp` (`PrintBand`) |
| Market-order collar | Yes, fixed default | `MarketCollarTest` · `include/OrderBook.h` |
| Self-trade prevention, cancel the incoming order | Yes, the default for every participant | `StpSemanticsTest` · `src/OrderBook.cpp` |
| Participant kill (one-shot cancel of all its orders) | Yes, a gateway message | `KillSwitchCompletenessTest`, `KillJournalTest` · `src/MatchingEngine.cpp` |
| Graduated kill switch (throttle, symbol and global halts) | An operator halts a symbol or every book and blocks a participant with `POST /controls`, and releases each; a restart keeps them <!-- claim:operator-controls --> A partial throttle cannot be set in the binary | `AdminControlsTest`, `CheckpointCompleteStateTest` · `src/AdminControls.cpp`, `include/GraduatedKillSwitch.h` |
| Per-participant rate limit | Off unless `rate_limit.default_rate`/`default_burst` are set; applied at boot and on SIGHUP | `EngineRateLimitConfigTest` · `src/main.cpp` |
| Sessions, auctions, closing cross | Only with `--session-schedule` | `SessionSchedulerTest`, `EngineSessionScheduleConfigTest`, `UncrossOracleTest` · `src/SessionScheduler.cpp` |
| MOC / LOC | Execute only with `--session-schedule`; without it nothing refuses them and nothing reaches the close (read from code, not tested) | `MocLocTest` · `src/OrderBook.cpp` |
| GTD / DAY expiry | Yes: a sweep every second plus a maker-side check; DAY needs a schedule or an expiry | `EngineExpiresGtdTest`, `GatewayExpiresGtdTest`, `AdmissionTifTest` · MatchingRules §8 |
| Shared-memory L2 feed `/orderbook_md` | Yes, published from the order port's event thread after durability; every entry names its symbol, and a book is republished from the gateway's snapshot after a dropped report <!-- claim:md-shm-resync --> | `MarketDataGapTest`, `GatewayMarketDataThreadTest`, `GatewayFeedResyncTest` · `include/MarketDataPublisher.h` |
| Admin HTTP port | Yes, loopback by default, bearer token required | `AdminAuthTest`, `AdminBindsLoopbackTest` · `src/AdminServer.cpp` |
| Order entry over TLS | Through a stunnel sidecar, not the engine: the order port binds 127.0.0.1 and refuses any other address unless `--gateway-allow-plaintext`; `deploy/tls` terminates TLS 1.2+ in front of it, `docker-compose.yml` runs it | `GatewayRefusesPlaintextTest`, `GatewayTlsSidecarTest` · `include/ConfigValidator.h`, `deploy/tls/stunnel.conf` |
| Webhook alerts | Plain HTTP only. One each for a halted journal, a failed report store, a halted feed, a disk nearly full, a lost primary or standby, a full queue, a stuck worker, store sync or checkpoint, and an operator's halt or block (Runbook §4) | `AlertDispatcherTest`, `FailureWatchTest`, `EngineFailureAlertsTest` · `src/main.cpp` |
| Pro-rata matching, LMM/DMM roles | Library | `ProRataLevelTest`, `LmmDmmTest` · `src/OrderBook.cpp` |
| OCO links | Library: no gateway message or admin route registers one | `OcoScopeTest` · `include/ContingencyManager.h` |
| Hierarchical risk, fees, CAT trail, queue backpressure | Library; their admin endpoints were deleted because they always answered zero | `include/HierarchicalRiskManager.h`, `include/FeeEngine.h`, `include/CatReporter.h` |
| ITCH 5.0 over MoldUDP64, SoupBinTCP retransmission | Yes, with `--itch-dest` (retransmission with `--itch-retransmit-port`); published from the order port's event thread after durability, counters on `/metrics` and `/prometheus` <!-- claim:itch-feed-binary --> The venue's day is announced by system events (`S`, `Q`, `M`, `E`), worked out from the books' own state changes (MatchingRules Rule 13.14). With `--itch-dest-b`, a second copy of every datagram on a line of its own <!-- claim:itch-two-lines --> | `OrderEngineItchFeedTest`, `OrderEngineItchFlagsTest`, `ItchVenueFeedTest` · `include/ItchVenueFeed.h`, `src/main.cpp` |
| ITCH tier 2: store, UDP re-request, snapshots, batching, heartbeats | Yes: `--itch-store` (re-requests across restarts), `--itch-request-port` (standard MoldUDP64 request over UDP), `--itch-snapshot-port` (late joiners), `--itch-heartbeat-ms`; messages share datagrams <!-- claim:itch-tier2-binary --> | `OrderEngineItchTier2Test`, `MoldStoreTest`, `MoldRequestServerTest`, `ItchSnapshotTest`, `ItchVenueFeedBatchTest` · `include/MoldPacketJournal.h`, `include/MoldRequestServer.h`, `include/ItchSnapshotService.h` |
| Replication, FIX, OUCH, SBE, DPDK, `GatewayServer` | Deleted | `EngineRefusesReplicationRoleTest` (a role refuses to boot) |

### Codebase

| Item | Count on this branch |
|---|---|
| Headers in `include/` | 76 |
| Sources in `src/` | 11 (`OrderBook.cpp` and `MatchingEngine.cpp` are each over 3,000 lines) |
| Binaries | `OrderEngine`, plus `MdSubscriber` (a feed reader) and the research library `OrderMatcherResearch` |
| TLA+ specifications | 10, plus two trace-validation modules; all 10 in `tla.yml` (`ReplicatedJournal`, `ReplicatedJournalVote` and `ReplicatedJournalReplace` model the quorum that runs with `--peers`) |
| Tests | `ctest -N` lists them; 715 on macOS at `a48cc27` (§11) |

---

## 2. Matching

`docs/MatchingRules.md` is the rulebook; it cites the code for each rule and lists known defects in its §10.

**Order types.** Limit, Market, IOC and FOK (order types here, not time-in-force values), Stop (a stop-market), StopLimit, TrailingStop, MIT, Iceberg (display at least 1/100 of size), Hidden, PostOnly, Pegged (MidPeg, PrimaryPeg) <!-- claim:peg-never-crosses -->, MOC and LOC. Time in force is GTC, GTD or DAY.
- A GTD or DAY order whose expiry has already passed is refused (`InvalidFieldValue`). IOC, FOK and Market orders with DAY need no session end. (`AdmissionTifTest`)
- Minimum quantity is met on arrival or the order is cancelled; an order cannot rest and wait for its minimum. A replace that would execute below an unmet minimum is refused. The uncross applies the same rule: an unexecuted minimum-quantity order the cross would fill below its minimum is cancelled untraded, and the cross is priced again without it. (`RestingOrderRulesTest`) **Gap:** an order the cross does not reach rests into Continuous with its minimum unmet, and as a maker it can still execute below it (§10).

**Priority.** Price-time FIFO. An order's age is a per-book arrival sequence, not a clock reading; it is re-drawn whenever the order loses priority (a price change, a growth, a peg move). This replaced a wall-clock timestamp that a checkpoint used to re-stamp, which changed an auction's outcome after a restart.

**Self-trade prevention** <!-- claim:stp-default-cancel-incoming -->: four modes; the binary uses the default, cancel the incoming order, for everyone. `DecreaseAndCancel` now reports the resting order's new size to its owner.

**Volatility breaker.** The band is checked at **every fill** inside the match loop, so a fresh order, a crossing replace and an elected stop are all held to it. <!-- claim:circuit-breaker --> A print outside the band does not happen: the book enters a volatility auction, the order keeps its in-band fills, and the rest joins the auction. The reference price is set only by a print, an uncross, configuration or a checkpoint; a rejected order can no longer seed it. (`PrintBandTest`) The threshold is fixed: `setCircuitBreakerThreshold` has no caller in `src/`.
- Elections latched while the book could not execute them, and stops the reopening cross printed through, elect at the transition into Continuous (the open, the end of a volatility auction, a halt resumed), and pegs reprice there. (`PrintBandTest`) If those elections trip the breaker again, the trip is journaled after the transition, and a restart lands in the same state from a checkpoint and from the plain journal (`CheckpointCompleteStateTest`, `reopen_trips_breaker`).
- Stops elected by one print execute, and are deferred past the 64-per-sweep budget, in arrival order: the stop, trailing-stop and peg lists keep arrival order when one is removed (they used to swap-remove). (`StopSweepOrderTest`; `validateIntegrity` checks the stop lists.)
- **Decision recorded, not settled:** an elected stop-limit is not re-screened against the admission band; only its prints are bounded by the breaker.

**Sessions and auctions.** PreOpen, AuctionOpen, Continuous, AuctionClose, PostClose, VolatilityAuction and Halted, through one enforced transition table. <!-- claim:tla-auction --> An uncross prints at one price, fills parked market orders first, and then allocates in arrival order. <!-- claim:auction-uncross --> This branch changed three things here:
- parked market and on-close orders keep arrival order when one is cancelled (it used to swap-remove);
- a same-owner pair is resolved before the cross only if both legs are executable at the clearing price, iterated to a fixed point;
- a close reached through a halt cancels released MOC/LOC and parked market orders.

`UncrossOracleTest` compares the uncross with an independent reference written from the rulebook on 40,000 random books per run. `SessionScheduler` drives the day only when `--session-schedule` is given; **by default the binary has no open, no close and no DAY expiry**.

**Pro-rata (library).** Allocation now covers the whole level (it used to stop at the first 1,024 orders) and an elected stop in a pro-rata book is allocated pro-rata. Neither binary path creates a pro-rata book. <!-- claim:prorata-lmm-floor -->

---

## 3. Order entry

`OrderEngine` is the only order-entry server, and `TcpGateway`'s native binary protocol is its only protocol. <!-- claim:gw-proto-compat -->

- **Authentication.** Credentials come from their own file (`user:secret:id[,id...]`); a malformed line fails the whole load. <!-- claim:gw-credentials-malformed --> The binary refuses to start without credentials unless `--no-participant-auth` is passed. <!-- claim:gw-auth-required --> A session logs in before its first order and may act only for the participants its credential covers, the kill switch included. <!-- claim:gw-login -->
- **Transport.** The engine speaks no TLS, so no login or order leaves the host in plaintext unless the operator says so: the order port binds 127.0.0.1, and any other address refuses to boot without `--gateway-allow-plaintext`. TLS terminates in stunnel with `deploy/tls/stunnel.conf` in front of that port: a client logs in, trades and gets its execution reports through it, a plaintext connection to the TLS port gets no answer, and the engine's own port refuses a connection on the host's other addresses. <!-- claim:tls-sidecar-e2e --> The shipped config accepts TLS 1.2 and up (1.3 when offered) with forward-secret AEAD suites only, and uncommenting its two mTLS lines refuses a client without a certificate. <!-- claim:tls-sidecar-config --> Native TLS in the engine and encrypting the UDP market data are choices not made (§9, lane tls).
- **Order ids** are the client's own, scoped by participant: the book holds `(participant << 54) | id`. Two firms may use the same id; neither can see or touch the other's order; a participant id of 1024 or more is refused on every request type, which closes the old "kill-all" sentinel. <!-- claim:gw-ids-per-participant -->
- **What an Ack means.** The order port answers after the worker has run the request and its journal entry has synced. An Ack says the request is durable, **not that the book accepted it**: a reject decided while matching (post-only, FOK, a cancel of an unknown id) still answers Ack, and the outcome follows as an execution report.
- **Heartbeats.** A session that sends nothing for 60 s is closed; one with nothing to say sends a heartbeat frame (a V2 header with its own flag, no payload), answered with an Ack in request order. Before a login nothing a connection sends keeps it past those 60 s. <!-- claim:gw-heartbeat -->
- **What a fill report counts.** Its cumulative and leaves are the order's own, by symbol and id, whatever a refused order that reused the id or an order of the same id on another symbol did; what the port keeps for them goes when the order ends. <!-- claim:gw-fill-state -->
- **Pipelining.** The order port's one event thread does not wait for a sync. An answer waits in its session's queue until a synced step end of its request's worker covers it, and meanwhile the thread reads and answers every other session; the report store syncs on a thread of its own. A session's answers leave in its requests' order, a report never before its own request's answer, an answer whose session has left reaches no one, and `stop()` answers what the port read. <!-- claim:gw-pipeline --> A session with 256 answers waiting is not read until half have gone out. What lockstep and pipelined clients see on one disk is in `docs/Runbook.md` §8, "What it costs".
- **Execution reports.** A `TradeNotification` goes to both sides of every fill; an `OrderUpdateNotification` goes to the owner for every status change, including the engine's own cancels (IOC/FOK/Market remainders, expiry, kill, session end, STP), a post-ack reject, and the outcome of each cancel, modify and replace. They leave only once the journal entry behind them is durable, and never if the journal refused it. <!-- claim:gw-exec-reports --> A session that stops reading is disconnected at 1 MiB of queued output, or with a report store after 60 s in which it takes nothing.
- **Stop elections and replaces.** A stop's election is reported once, as `Triggered` (status value 7 on the wire; not terminal, not an execution), before any fill it makes. A replace is restated before the sweep its new price causes, so its own fills carry the new leaves. (`GatewayExecutionReportTest`, case `elections`)
- **Report streams** (`--report-store`). Each participant's reports are numbered from 1 with no gaps and written and synced to the store before they leave for any socket. A session that logs in and resumes after N is sent N+1 onward, once and in order, then its live reports, whether it disconnected, was reaped for not reading, or the engine restarted in between (kill -9 included). <!-- claim:gw-report-resume --> A drop-copy credential (`user:secret:ids:drop-copy`, or `*` for every participant) hears every report of the participants it covers, tagged with participant and number, can resume each, and has each order it sends refused. <!-- claim:gw-drop-copy --> A client that never resumes gets the frames it always got. Resume needs participant auth.
- **What is still not delivered:** without `--report-store`, a report to a participant with no live session is dropped and counted. With it and a journal, a stream is a function of the journal, and a restart stores every report a crash kept from the store, once and with its number, before the order port opens. <!-- claim:gw-report-regeneration --> What that cannot bring back is in `docs/Runbook.md` §8, "What can still be lost". The library's synchronous `TcpGateway` mode sends no reports.

---

## 4. Durability and recovery

> **One node, a pair, or a quorum of three.** Recovery is from the journal on local disk. A standby (§7) follows it asynchronously and is promoted by hand, so it can be missing the last acknowledged orders. With `--peers`, three nodes acknowledge an order once two disks have it, and a promotion, still by hand, wins a vote that takes the old primary's quorum away (`docs/HighAvailability.md` §5, phase 2; §7).

- **Journal.** A CRC-32-checked log of requests with a 48-byte header (magic, version, record size, epoch, what the checkpoint covers, its own CRC, the journal's own number). `OrderEngine` syncs it in groups by default (`--journal-sync immediate`: one sync per entry): either way each entry is synced before the order port answers. <!-- claim:gw-durable-ack --> A torn final write is cut and kept in `<journal>.torn`; anything else that does not decode refuses boot. <!-- claim:journal-torn-tail --> A new journal file's directory is synced before its first record.
- **Term and log index** (journal format v4). Every record carries the index it was given when it was appended, 1 for the first a journal ever held, and it keeps that number across checkpoints, restarts and `kill -9`; replay refuses a gap, a repeat or a term that falls. <!-- claim:journal-log-index --> A checkpoint used to renumber the log from 1. A v3 file is read, and appended to as v3, until the next checkpoint rewrites it as v4; after that no older build reads it (Runbook §2). The term is the node's, durable in `<journal>.term`, never lowered by a crash; a damaged term file, or one below the journal's records, stops the boot. <!-- claim:node-term --> A single node stays at term 1.
- **Replication link** (phase 1; `include/ReplicationLink.h`). A primary ships its journal records to one standby, asynchronously: an order acked and not yet shipped is lost if the primary is.
  - The standby's journal holds the primary's records, each with the same index, term and content, across checkpoints and wherever the connection breaks. <!-- claim:repl-same-records --> A record's position in its file, and the CRC over it, are each file's own.
  - A record is shipped only once it is durable on the primary, and acknowledged only once it is durable on the standby. <!-- claim:repl-durable-first -->
  - Two nodes whose cluster id, configuration hash, journal format or term differ, or whose records at the standby's last index do, do not connect; both log both values. <!-- claim:repl-handshake --> Nothing is cut: the operator copies the journal and its term file.
  - A node that holds a term takes nothing from a primary of a lower one, on a connection already open included. <!-- claim:repl-lower-term -->
  - The shipper has a thread of its own, reads the journal file and takes none of the engine's locks, so a standby that stops reading does not hold up the engine. <!-- claim:repl-stalled-standby --> While a standby is connected, or was less than 5 s ago, a checkpoint waits up to 5 s for it, then is skipped and tried again; once the journal is 256 MiB it goes ahead and the standby needs a copy. A standby away for longer holds nothing back.
- With three voting nodes (`QuorumNode`, phase 2) a record is committed once it is durable on two of them, counting only records of the primary's own term, and a replica that stops reading holds up neither the primary nor the commit. <!-- claim:quorum-commit --> A node votes once a term, and its vote is on its disk before it is answered. <!-- claim:quorum-vote --> A replica cuts records the primary does not have, durably before it writes after them, and never one it knows to be committed. <!-- claim:quorum-cut --> A primary that was replaced commits nothing more, and does not lead again without a restart as a replica. <!-- claim:quorum-step-down --> A witness can be elected to pass acknowledged records on to an engine that lacks them, and no other record of its own ever leaves it. <!-- claim:quorum-handover -->
- **Write-ahead.** Every change to a book is recorded before it is applied:
  - a write or sync error halts the journal, and from then on **nothing changes a book**: cancels, modifies, replaces, the kill switch, expiry and session transitions are refused or suspended until a restart, and the admin book views answer 503; <!-- claim:journal-halt-freeze -->
  - a new order, a cancel, a modify, a replace, a session transition and an uncross, on both engines, run their refusal checks, then the journal write under the book's lock, and only a write that stands lets them change anything; an operation that can trade first cancels every order due on its clock, each cancel written first, and reads no clock after its own record, so it applies as replay will; an expiry sweep and the engine's own cancels (kill, DAY close, OCO siblings) write each cancel first and stop at the first refusal. Under Immediate sync (`--journal-sync immediate`) the book in memory after a refused write is the book a restart replays. <!-- claim:journal-write-ahead --> (`JournalWriteAheadTest` compares the two for a new order that rests, trades, meets an expired maker or trips the breaker, two transitions, the opening uncross, the volatility reopen and an expiry sweep halted after its first cancel, on both engines; against the code before the change 20 of those 22 cases differed, and so did a replace that meets an expired maker with no write refused at all. `JournalRecordBeforeEventTest` covers cancels, modifies and replaces.) Under GroupCommit (`OrderEngine`'s default) a write joins a batch and the operation is applied before the batch is written, so a batch that fails is cut whole with its operations still applied in memory until restart; nothing they produced is shown, and each is answered Error (`JournalHalted`);
  - on an async engine only a book's worker changes it: the kill, expiry and session-end DAY sweeps run there as requests, so an engine cancel reaches the order port and its feed only after the sync that covers its record, whatever the sync policy. <!-- claim:async-book-ownership --> The DAY sweep used to cancel on the caller's thread, where under GroupCommit a worker's step end could release a cancel before its record was synced (`DaySweepWorkerTest` reproduces it deterministically against the old code);
- **Replay on boot.** Both the plain journal and a checkpoint are replayed before any port opens. <!-- claim:journal-replay-on-boot --> Replay now counts entries *applied*: any entry the live engine applied and replay refuses stops the boot with `replay_entry_refused` (a legacy journal under `--replay-legacy-journal` only warns). A cancel, modify or replace record whose own book lacks the order is a no-op; only a legacy journal falls back to searching the other books (`MIDS-10`). This closes the review's most severe finding, that a checkpoint of a closed or halted book restored zero orders and logged success.
- **Checkpoints** replace the journal atomically <!-- claim:checkpoint-atomic --> and now carry everything later matching depends on: each order's age, the anchored band, the reference and last-trade price, the volatility auction's dwell clock, the engine kill switch and the graduated switch's scopes, stop latches and trail references, peg and LOC queue order, and session state. <!-- claim:checkpoint-restore --> `CheckpointEquivalenceTest` runs a random 400-operation flow, cuts it at a random point three ways (live, checkpoint, plain journal) and requires identical trades, updates and books after every later operation. GTD and DAY orders expire before, at and after the cut, and a two-worker engine is cut while requests are queued and compared with one never cut and one restarted from its journal.
  - It also compares every order's status, and runs `validateIntegrity` on the live book after every operation. Comparing status found that an order part-filled by an uncross read `Accepted` live and `PartiallyFilled` after a restore; the uncross now sets `PartiallyFilled`.
  - It also lets volatility auctions reopen on the clock before, across and after the cut. A restart from the plain journal inside a started dwell is held to the same: the dwell's start is a record of its own.
- **Graceful stop.** SIGTERM drains the queues and checkpoints every resting order, DAY orders included, in every trading state.
- **Report store** (`--report-store`, lane dropcopy). A file of its own: fixed CRC-checked records, a torn tail cut at boot, a damaged record with whole records after it refusing the boot. What a pass of the order port's event loop releases is written in one `pwrite` and synced once on the store's own thread, before any of it is sent; the loop goes on meanwhile, and what later passes release waits for the next sync (lane pipeline). A client's answer waits for the journal's sync, its reports for the store's too. A store that cannot write or sync withholds every report and refuses every request until a restart. Its index (4 bytes a report) is in memory and rebuilt by reading the file at boot. Measured costs are in `docs/Runbook.md` §8, "Report streams".

---

## 5. Performance: what is known

**One run, on a shared VM, and no headline figure.** `bench-x86.yml` ran once on `main` at `71b332f` (run 44027950500, 2026-11-17): a GitHub-hosted Ubuntu 24.04 VM, Intel Xeon 6975P-C, 4 vCPU, clang 18, pinned to one core, five repetitions of `HonestBenchmark`. Every step exited 0, and its raw output is in [`results/71b332f962e0af4dc15570183530efc07e1cd7e1/`](./results/71b332f962e0af4dc15570183530efc07e1cd7e1/). A shared VM supports order-of-magnitude statements, not an SLA. The figures that earlier versions of this document led with (a core-matching P50 from one unlogged bare-metal session at `d2e688c`, with a PGO profile trained on the workload it was measured on) stay withdrawn from this document.

| At `71b332f`, hosted x86 VM, production build (x86-64-v3, no io_uring) | Result |
|---|---|
| Core matching, no listener (`HonestBenchmark` Path A), median of five | P50 143 ns (136–149), P99 596 ns |
| The book with a counting listener attached (Path L), median of five | P50 208 ns, P99 797 ns |
| Engine submit (Path B), median of five | P50 226 ns, P99 834 ns |
| Journal on, ack before durable (Path C) | P50 325 ns, P99 132 µs, 334–402k orders/s |
| Durable ack (Path D, one fsync per order) | P50 95 µs, P99 141–171 µs, 10.7–11.0k orders/s |
| Venue-shaped flow (`RealisticFlowBenchmark`) | combined P50 204 ns, P99 506 ns; cancel 331 ns against 171 ns for a new order |
| First touch after eviction (`ColdCacheBenchmark`) | 3.47 µs P50 against 366 ns warm |
| Open loop on one core (`CoordinatedOmissionBenchmark`, fixed arrivals, latency from the intended start) | P99 8.8 µs at 2M ops/s; at 3M ops/s 58.0% of operations start late and P99 is 995 µs; at 4M ops/s every operation starts late |
| Sustained async load (`SustainedLoadTest`, four producers, eight symbols) | held 50k/s and 400k/s for 20 s each: every order processed inside the offered window, no backlog at the end |

How to read it:
- **It is not comparable with the earlier run.** The one earlier dispatch (at `adc7b5b`, before this branch's changes) drew an AMD EPYC 9V74, and its Path A P50 was 280 ns. This one drew an Intel Xeon. The difference is the machine, so the two runs together say nothing about what this round's changes cost or saved; that needs both commits on one machine, which has not been done.
- **The listener's cost is now measured once.** Every number at `adc7b5b` was listener-free, and the shipped binary always attaches one. Level totals are now maintained incrementally; `LevelTotalsTest` proves the per-update work is independent of depth by counting, not by timing, and Path L above is the same book as Path A with a listener that only counts.
- **This run includes every change of the round** that could move a row: the price band consulted on every fill, a per-book counter in place of a clock read per order, execution reports passed through an MPSC queue, and a cancel, modify or replace journaled from inside the book's lock before it changes the book.
- **The durable-ack row measures the runner's disk.** The script's probe on the journal directory took 0.21 s for 1,000 synced 4 KiB writes.
- **The other two builds are in the raw output, not in the table.** With a PGO profile trained on this same workload, Path A's median P50 was 119 ns. The `-march=native` build with io_uring was no faster than the production build (152 ns), and one of its five Path C repetitions fell to 28.9k orders/s.
- **`SustainedLoadTest`** fails when the backlog at the end of the offered window exceeds 100 ms of offered load. At `adc7b5b`, on the other machine, the 400k/s run decayed to about 107k/s; here it held.

What that leaves:
- **The latency and throughput of the shipped configuration are not measured anywhere.** `OrderEngine` answers a request once its journal entry is synced, alone or with up to 63 more, so its throughput is bounded by the disk's sync latency; the A/B gate times its order port, and publishes no figure; the Path D row (a synchronous engine, not `OrderEngine`) is the nearest measurement.
- The lanes of this round ran `HonestBenchmark` before and after their changes on an Apple Silicon laptop to look for regressions. Those runs are indicative only (a ~41 ns clock tick, other lanes loading the machine), their outputs are not in the repository, and none is quoted here.
- The latency gate in CI (`BenchmarkRegression`) cannot catch a doubling: its thresholds sit far above what it measures, and a hosted runner's single-run P99 moves by about as much on unchanged code. The A/B gate in `benchmark-gate.yml` is the instrument for that, and it is not a required check.
- `BENCHMARKS.md` keeps the history of earlier measurements with their provenance; `docs/PERF_SOURCES.md` gives every number in these documents its source.

---

## 6. Verification

**Tests.** `ctest -N` lists the suite: unit, property, differential, chaos and fault-injection, crash-recovery, real-binary shell tests, and benchmarks. The count measures how many targets exist, not how much behaviour they pin. Mechanisms worth knowing:
- `CheckpointEquivalenceTest` (above) and `UncrossOracleTest` (the uncross against an independent reference on random books).
- `LevelTotalsTest` checks every published L2 level against a recomputation from the orders after every operation, and `validateIntegrity` now checks the level totals everywhere it runs; each of the nine maintenance sites was removed in turn and the test failed each time.
- `CrashRecoveryE2ETest` SIGKILLs the real binary mid-stream and checks that every acked order and every reported trade is in the replayed journal.
- `DifferentialFuzzTest` against a reference book; `PropertyTest`; `fuzz_gateway_engine` (libFuzzer through the gateway framer into the engine).
- Sanitizer lanes (ASan/UBSan, TSan), a fault-injection build, an io_uring lane, and `scripts/verify_linux.sh` to run a lane in an `ubuntu:24.04` container.

**Coverage** of the match path was measured once, by the review on `main`: about 95% of `OrderBook.cpp` lines and 86% of its branches. It has not been measured on this branch.

**TLA+.** Ten specifications, checked by TLC at small bounds; `docs/Verification.md` gives each one's properties, bounds and the code it models. `spec/check.sh` now checks for deadlock (it used to disable that for every spec) and pins the TLC jar by hash.
- `MatchingEngine.tla`: price-time matching with STP, modify and replace; 2,732,033 distinct states at `MatchingEngine.cfg` (three orders) and 10,637,301 at `MatchingEngineDeep.cfg` (four orders at one price, so a fill reaches a level three deep), and 24,811,017 at `MatchingEngineDeepPrices.cfg` (four orders at two prices, quantities to 2). Eight broken configurations must fail. <!-- claim:tla-matching-engine -->
- `Auction.tla` (199,348 distinct), `MpscQueue` (3,672), `EngineConsumer` (323), `SnapshotLocked` (221,140). <!-- claim:tla-concurrency-specs --> The queue property is "nothing invented or duplicated, per-producer FIFO, everything consumed" under sequentially consistent interleavings, not linearizability; the C++ uses weaker atomics. `MpscQueueBroken.cfg` (a slot published before it is written) must fail.
- `Oco` (198) models library code the binary never calls. Of `Risk` (800), the binary runs the position ledger and not the tiers. <!-- claim:tla-small-specs -->
- `ReplicatedJournal` models the replicated journal of `docs/HighAvailability.md`, which runs with `--peers` and whose traces from the chaos runs TLC checks against it: one primary per term, one acker per term, every acked record durable on a quorum and held by every later primary, nothing a deposed primary writes acked in its term, resynced replicas a prefix of the primary. A broken configuration per finding of the deleted replication's audit, and one that commits an older term's record by counting replicas, must fail on its property, and three witnesses must fail too, so promotion, acks after it, a deposed primary's writes and a resync that cuts a suffix are all reached; the deleted `Replication.tla` passed only because its backup could never promote. <!-- claim:tla-replicated-journal -->
- **Trace validation, first cut.** `TraceValidationTest` runs 300 seeded `OrderBook` flows (limit orders, cancel, modify, replace) and has TLC check each trace against `MatchingEngine.tla`; a reordered sweep is rejected. It covers only what the spec models, drives `OrderBook` directly, and skips without Java.
- What TLA+ does not give: a refinement proof. The specs model the design at small bounds; the trace check is sampled, not exhaustive.
- `tla.yml` passed on the pull request at `88b8e32`, trace validation included, with the pinned `v1.7.4` TLC jar. Its first two runs failed for reasons in the workflow, not the specs: the hash first pinned was of a `v1.8.0` pre-release jar that is rebuilt in place, and one check expected a newer TLC's wording. The figures above are from one local run on 2026-11-14 and were reproduced with the pinned jar.

**The documents are checked too.** `ClaimsCheckTest` ties each `<!-- claim:ID -->` marker in this file and four others to a row of `docs/CLAIMS.md`, and requires each test the row names to exist and its source to contain one of the calls the row's evidence entry lists. That catches a test that never reaches the claim's subject; it cannot show that the test asserts the claim. `DocPerfNumbersSourced` requires every performance number in this file and four others (percentages and per-order ratios included) to have a source row, and a withdrawn, unrecorded or estimated number to say so in the document where it appears.

---

## 7. Operations

- **Boot refuses an uncontrolled order port.** `OrderEngine` exits 1, listing every problem, without: a price band for every symbol, a journal, a position limit for every participant its credentials name, credentials, and an admin token. Each is waived only by name (`--no-price-band`, `--no-journal`, `--no-risk-limits`, `--no-participant-auth`, `--admin-no-auth`). A `--config` that cannot be read, or has a line that is not `key = value`, is fatal. <!-- claim:boot-requires-controls -->
- **Config keys that are not applied are refused**, not ignored: `instrument.<s>.tick_size`, `lot_size` and `participant.<id>.otr_limit`. Every book has a fixed 0.0001 tick and at most 200,000 ticks of band; per-instrument tick size is not supported.
- **Admin HTTP** (`--port`, default 8080): binds 127.0.0.1 unless `--admin-bind` <!-- claim:admin-loopback -->; every endpoint except `/health` and `/readyz` needs the bearer token <!-- claim:admin-auth -->; the port opens after replay. Endpoints: `/health`, `/readyz`, `/metrics`, `/prometheus`, `/book`, `/auction`, `/audit`, `/otr` (symbol 0 only), `/journal/head`, `/version`, and the test-only `/chaos/order` (off unless armed). `/fees`, `/risk` and `/cat` were deleted.
- **SIGHUP** re-reads the config; only the rate limit takes effect.
- **A warm standby** (phase 1 of `docs/HighAvailability.md`; Runbook §10). `--replicate-listen` makes a primary, `--standby-of` its standby, `--cluster-id` and `--node-id` name them; a set that is unsafe or half given refuses to boot. <!-- claim:repl-flags-refused --> The nodes compare one hash of what decides admission and matching, <!-- claim:repl-config-hash --> and a reload that would change it under an attached standby is refused. The link crosses hosts only through two mutual-TLS sidecars that take the other node's certificate from the cluster's CA and no other. <!-- claim:repl-sidecar-mtls --> `POST /promote`, `GET /replication` and six gauges are the operator's side. `scripts/standby_failover.sh` kills a primary under load, promotes its standby and checks what was lost, and runs in CI.
  - A standby at record N holds the books, positions, kill switches, trade ids and report streams that its primary would hold if it stopped at N and restarted, across its own checkpoints and restarts; where it cannot, it stops taking records, says why and refuses promotion. <!-- claim:standby-equals-primary -->
  - While it follows it opens no order port or feed, runs no worker, expiry timer, DAY sweep or session schedule, and journals nothing of its own but checkpoints; a promotion starts all of them. <!-- claim:standby-own-nothing -->
  - A promotion makes the new term durable before anything uses it. Killed at any step, the node restarts as a standby or as a primary of the new term, never of the old one, and takes no more of the old primary's records. <!-- claim:standby-promotes-durably -->
- **A quorum's nodes** (phase 2 of `docs/HighAvailability.md`, §5.2). What the order port, the replica and the checkpoints do once the engine has a commit point (`MatchingEngine::setCommitPoint`, `include/QuorumGate.h`); without one nothing here applies.
  - An answer leaves once its record is durable on this node and on enough replicas for a majority. <!-- claim:quorum-ack --> The same holds for every execution report, stored report, drop copy and market-data message, and for what a checkpoint covers. <!-- claim:uncommitted-never-leaves -->
  - Without a quorum requests wait, up to a limit for each session and one for all; past it they are refused, and `/readyz` says `no_quorum`. <!-- claim:uncommitted-bounded -->
  - A primary that has heard a newer term refuses every request, answers nothing that was waiting, sends nothing more and ends with exit code 75. <!-- claim:deposed-silent -->
  - A replica applies, reports and checkpoints only committed records, and is never cut below them. After a vote it opens only once its new term's first record is committed. <!-- claim:replica-committed-only -->
  - `--peers` names the other two nodes and `--journal-only` makes a node a witness; an even, repeated, half-given or unsafe set refuses to boot. <!-- claim:quorum-flags-refused --> The Runbook's procedures run on three real nodes: with two gone no order is acknowledged and one node back releases it, and a hung primary that was replaced exits 75 and follows. <!-- claim:quorum-rehearsed -->
  - Clients and subscribers go on with the next primary (phase 3). Its feed is a session of its own, named by the term and numbered from 1, so no number is used twice; a client resumes its reports with no gap and no repeat; and of its unanswered orders it can tell the committed from those that never will be, and send only the latter again. <!-- claim:failover-clients --> `deploy/ha/keepalived.conf` keeps one address for clients on the node that trades.
  - A node that was down while the primary's checkpoints dropped what it lacks gets the primary's files by itself and restarts on them (phase 4). <!-- claim:rejoin-by-copy --> One that lost its disk is started again empty, under its old id: it elects nobody and makes up no quorum until the other two have answered it and it has what the primary has. <!-- claim:empty-disk -->
  - `scripts/chaos_ha.sh` puts three nodes under load, kills, stops, cuts off and slows them, stalls their disks and promotes under them; then it checks everything the clients were told against every node's files, and TLC checks every node's trace against `spec/ReplicatedJournalVote.tla`. CI runs five minutes of it on every push and an hour of new seeds each night. The same checker fails the asynchronous pair.
- **Docker.** The image loads `config/engine.conf.example` and journals to a volume; compose publishes TLS only: order entry on 9443 and, on the host's loopback, the admin port on 8443, both through its `tls-sidecar` service, which runs as uid 10001 in the engine's network namespace; the engine's own 9001 and 8080 stay on loopback there. CI's compose job (`scripts/compose_smoke.sh`) starts the shipped file, trades over TLS, finds 9001 and 8080 closed from the host and from another container, and rotates the certificate.
- **Runbook.** `docs/Runbook.md`. A CI job, `runbook-smoke`, runs its bash blocks; it passed on the pull request at `88b8e32`.

---

## 8. Research layer

`bcs_research/` drives the engine from Python through a pybind11 bridge to study the Budish–Cramton–Shim latency arms race; `paper/bcs_paper_draft.md` is a draft, not peer reviewed. The adversarial review read it as a referee and recommended major revision; its findings stand on this branch, which did not touch the research layer:
- the batch-auction results (Exp 4) **do not reproduce** on the current engine, and no result file records the engine commit it ran on;
- the competing-maker headline is gross of fees, and at ordinary maker and taker fees the sniper's edge mostly disappears at three or more makers;
- the envelope check against external data cannot fail, the simulation tick is never varied, and "model-checked" overstates what TLA+ covers (no oracle for the uncross at the time; no participants in `Auction.tla`).

`NoResearchInEngineTest` fails if the engine library or `OrderEngine` carries a research symbol.

---

## 9. Open decisions for the author

Each lane of this round chose a rule where the review did not settle one. They are written into the rulebook and are listed here to be confirmed or reversed.

**Checkpoint and replay (lane a)**
1. Order age is a per-book arrival sequence, re-drawn whenever an order loses priority; a triggered stop keeps its admission age.
2. Only the engine-wide kill flag and the graduated switch's scopes persist; throttle credit and `kill()` do not.
3. A refused order or replace leaves no trace in the age counter or the reference price. OTR `ordersSubmitted` still counts refused orders live, which plain replay cannot reproduce.
4. Replay refusals stop the boot, except a legacy journal under `--replay-legacy-journal`; a cancel that finds no order is not a refusal.
5. The volatility dwell start is journaled when it happens as well as carried by checkpoints, so any restart reopens the auction when the live book would have. (It used to be in checkpoints only, and a crash started the dwell again.)

**Breaker, STP, minimum quantity (lane b)**
1. The breaker is per print: a sweep stops at the band, keeps its in-band fills, and the rest is an auction arrival.
2. Replay evaluates the breaker, so a replaying engine must use the live threshold.
3. A replace is no longer refused on its limit price; `VolatilityCircuitBreaker` is never emitted (kept for the wire).
4. A FOK or minimum-quantity order the band cannot fill is refused or cancelled without tripping the breaker.
5. Elected stop-limits and trailing stops are not re-screened against the admission band.
6. Before the first print there is no reference, so no breaker and no band; an uncross seeds it if none is set.
7. Minimum quantity is met on arrival or the order is cancelled. (Amended by lane j2: the uncross now enforces it too; only orders the cross does not reach rest with an unmet minimum, unprotected as makers.)
8. `DecreaseAndCancel`'s update to the resting order carries that order's own status.

**Execution reports and ids (lanes c and j)**
1. A report with no live session is dropped and counted unless `--report-store` is set; then it waits in the store for the participant's resume (lane dropcopy, below).
2. With auth off, a session receives reports for every participant it has claimed, from the claim onward.
3. Reports are always on, unsolicited, with `clientRequestId` 0; lockstep clients must skip them.
4. `Accepted` updates are sent too; on the async path an Ack means "ran and journaled", not "booked".
5. A full report queue drops and counts the event; the worker never blocks.
6. The library's synchronous `TcpGateway` sends no reports.
7. Under a non-Immediate journal, reports force a flush per request; since lane pipeline, per run of requests queued behind one another on a worker (at most 64).
8. Cancel, modify and replace must name the participant that entered the order; journals written before scoped ids hold unscoped ids, so after an upgrade those orders cannot be cancelled by id unless their participant is 0.
9. An amend outcome is an `OrderUpdateNotification` whose `rejectReason` on a non-Rejected status means "refused"; "no such order" is `Rejected`/`OrderNotFound`.
10. While the journal is halted the admin book views refuse; the in-process `getSnapshot` still serves memory.

**Report streams and drop copy (lane dropcopy)**
1. The report store is opt-in (`--report-store`): the binary boots without one as before, and nothing is replayed then.
2. Resume needs participant auth; with `--no-participant-auth` a resume frame is refused, since a claimed participant is no reason to hand out its history.
3. Numbers are per participant, not per session or credential: a session covering several participants resumes each with its own frame (`GATEWAY_FLAG_RESUME`, after the login, not part of it).
4. Tagging is opted into: a session's reports carry their participant and number (a 16-byte trailer, `GATEWAY_RESPONSE_FLAG_STREAM`) from its first acknowledged resume; a drop copy's always do. `sizeof(GatewayResponse)` is unchanged.
5. One `pwrite` and one sync per event-loop pass, before the pass's reports are sent, using the journal's barrier (`F_FULLFSYNC` on macOS): a lockstep client pays a second sync per order.
6. A store that fails withholds every report and refuses every request until a restart, as a halted journal does; trading cannot continue unreported.
7. Retention: one file per trading session, never trimmed or rotated by the engine; rotating it (engine stopped) restarts every stream at 1, and a client's resume beyond the end is an Error naming the end.
8. A drop copy without a store hears reports live, numbered 0; its kill-switch message is refused like any order.
9. A stored record that no longer reads back during a replay disconnects the session rather than skipping the number.
10. A report dropped on a full queue leaves no mark in its stream (the numbers are given at store time).

**Halted journal (lane d)**
1. The kill switch is refused on a halted journal; `setKillSwitch(true)` still sets its in-memory flag.
2. Engine-initiated cancels are journaled before they are applied.
3. Every change to a book is recorded before it is applied, so the request whose own record halts the journal changes nothing (engine round 2; it used to stay applied in memory until restart). The admin book views still answer 503 while halted: under GroupCommit the book can be ahead of the disk by a failed batch (Rule 2.7).
4. Under GroupCommit, `durableClientAcks()` reports false and `startAsync` silently turns the gate off rather than refusing.
5. A directory that cannot be synced halts the new journal at its first record rather than refusing to boot.

**Level totals and benchmarks (lane e)**
1. Every notify draws a sequence number, listener or not, so a listener-free book's trade sequence numbers changed.
2. Pro-rata `DecreaseAndCancel` publishes the shrunk level at once (an extra L2 update).
3. `SustainedLoadTest` fails above 100 ms of backlog; `bench_x86` records the 400k/s run without failing the whole run.
4. The coordinated-omission benchmark defaults to fixed arrivals for comparability; Poisson is arguably the honest default.
5. No absolute latency threshold change; to catch a doubling, make the A/B gate a required check.

**Auction, OCO, admission (lane f)**
1. A same-owner pair is resolved before the cross only if both are executable at the clearing price, to a fixed point.
2. The in-loop auction STP branch is deleted and replaced by an assertion.
3. A halted close cancels released MOC/LOC and parked market orders, status `Cancelled`.
4. OCO links are scoped to the book and the live order, with no owner argument.
5. A past expiry is refused as `InvalidFieldValue`; Market joins IOC and FOK in needing no session end for DAY.
6. Fat-finger setters throw past the symbol bound.

**Boot and config (lane g)**
1. Waivers are per control and named; a waived control that is configured anyway still applies.
2. With credentials on, every credentialed participant needs a position limit; with auth off and no waiver, the `participants` list must be non-empty.
3. `tick_size`, `lot_size` and `otr_limit` keys are refused, which breaks existing configs that set them.
4. Fees, risk tiers and CAT were deleted from the binary's surface rather than wired.
5. The image defaults to the example config (participants 100 and 101) and a journal on its volume; other participants need a mounted config or the engine refuses to start.

**Second follow-up lane (j2)**
1. `Triggered` is a new status on the wire (value 7), reported once per election, deferred or not; it does not change `Order::status`.
2. Every transition into Continuous runs the stop, trailing-stop and peg sweeps, so pegs also reprice at the open. A reopen whose elections trip the breaker is applied and journaled, then its trip is journaled.
3. An order the cross would fill below its minimum is cancelled untraded and the cross is priced again. An order the cross does not reach rests into Continuous with its minimum unmet, unprotected as a maker; cancelling those at the reopen is the remaining option.
4. Replay searches other books for a missing order only in a legacy-epoch journal; in any other journal a record that misses its own book is a no-op.
5. On a replace the minimum-quantity screen runs before risk, so when both would refuse, the reason is `FOKInsufficientLiquidity`.

**Formal methods (lane h)**
1. `Oco.tla` and `Risk.tla` were kept as library-only specs. (The binary has since come to run `Risk`'s position ledger, for position limits.)
2. The auction self-cross and the replace/breaker interaction are covered by tests and stated as outside the specs, not modelled.
3. Traces are a TLA+ module, not JSON.
4. `check.sh` pins the TLC jar's hash.
5. `MatchingEngineDeep` uses one price; price priority across levels is checked at `MatchingEngine.cfg` and `MatchingEngineDeepPrices.cfg`.

**Lane tls**
1. TLS terminates in a stunnel sidecar (`deploy/tls`) in front of a loopback order port; the engine links no TLS library. Native TLS would put OpenSSL's code and its CVE cadence inside the matching process for one port a sidecar already covers; the cost is a second process and a measured round-trip increase.
2. The order port's default bind is `127.0.0.1` (it was `0.0.0.0`), the library's `TcpGateway` default too, and an address off loopback refuses to boot unless `--gateway-allow-plaintext`. The rule holds with `--no-participant-auth`, since orders still cross.
3. The opt-out is a flag or `OB_GATEWAY_ALLOW_PLAINTEXT=1`, with no config key, like every other waiver: a config file travels into tickets, and a waiver should show on the command line.
4. The admin port is not refused off loopback: it already binds loopback by default, and the Docker image widens it for probes. Its bearer token crosses the network in plaintext wherever it is widened without TLS in front; compose no longer widens it (lane edge).
5. The SoupBinTCP retransmission and snapshot ports are not refused off loopback: they serve public market data and check no password. The UDP feed and re-request server are not encrypted, by choice: what they carry is what every subscriber of a multicast feed receives.
6. Client certificates are off by default. Switched on, a certificate can be revoked (a CRL) and tied to one account: the sidecar gives each participant's certificate a loopback address of its own, and the account's credential names it (`from=127.0.1.1`). An account with no `from=` is held by its secret alone, as before. The sidecar resumes no TLS session, because a resumed one skips the certificate check: with resumption on, a session saved under one participant's certificate opened as another's. <!-- claim:tls-cert-binding -->
7. In compose the sidecar shares the engine container's network namespace, so the engine stays on loopback even there; the cost is that an engine container restarted outside compose needs the sidecar restarted.

**Lane pipeline**
1. With execution reports on (`OrderEngine`), the order port answers a request once a synced step end of its worker covers it, instead of waiting on the event thread for every worker to drain (roadmap D7). An async engine without reports (the library) and the sync engine answer as before. A kill switch is queued on every worker and answered once the last has swept its books (10).
2. A session's answers leave in its requests' order, even when a later request's worker is durable first: a session whose requests span workers waits for the slowest. Answering out of order would need every client to match answers by `clientRequestId` (V2 only).
3. A report waits only behind a frame already held for its session (its own request's answer, if that is held), not behind a later request's answer still waiting: a session that pipelines always has one waiting, and holding every report behind it filled the session's 1 MiB cap and disconnected a client that was reading. Each answer's target is its exact ring position (`MatchingEngine::lastQueuedEnd()`), so a report cannot pass its own answer when another thread queues to the same worker at the same moment.
4. `OrderEngine` syncs the journal in groups by default (`--journal-sync group|immediate`): a step end whose worker has its next request queued leaves the sync to that request's, at most 64 in a row, and a lone request syncs at once. On the two disks measured (Runbook §8, "What it costs") a session with many requests in flight went many times faster than under Immediate, and lockstep was no slower. Immediate stays a flag away. With group the GroupCommit halted-batch case (§10, Durability) applies to the binary.
5. A session with 256 answers waiting is not read until 128 have gone out: TCP pushes back on the client, as when each request waited. It is not refused. Many sessions pipelining at once can still fill a worker's 8192-slot ring, which answers `QueueBackpressure` as before.
6. A synced step end lost to a full report queue is filed on the side (a short mutex-guarded list) and released as if it had arrived, so no answer waits for a step end that may never come; its events stay lost, as before.
7. The event thread is woken (a pipe) at the end of a worker's run of queued requests and every 64 step ends within one, not at each: a pass carries many answers, and the ITCH feed still packs a pass's messages into shared datagrams.
8. `stop()` waits for the workers to run what the port read, syncs once and answers it (Error if that sync fails), then stores and sends its reports; `OrderEngine` stops the gateway before the engine. A request still unread in the kernel gets no answer, as before.
9. The report store's sync runs on a thread of its own, one sync in flight: the event thread hands it what a pass released and goes on, and sends it once synced, in release order. A store that fails withholds everything, as before. A resume during a sync is answered at the stored end; the report being synced reaches that session live after it.
10. A kill switch's cancel reports go out as each worker makes them, so they may come before its Ack, which means every book is swept. They used to follow it, which took the event thread waiting for every worker: one stuck worker stopped the port for everybody. A kill switch that finds a worker's queue full is an Error (`QueueBackpressure`) although the other workers sweep; the client sends it again.
11. Each operator control runs on a thread of its own, because its journal write can wait for the disk before any worker is asked. The admin port waits 5 seconds for it, as long as a checkpoint gives a worker. 202 means not finished; 200 still means made on every book and durable.

**Lane soak**
1. The soak harness (`tools/SoakHarness`, Runbook §12) is C++ linked against the engine library, so that after a kill -9 it reads a copy of the journal and the report store the way the engine does; it drives `OrderEngine` only through its flags, its order port and its admin port. `scripts/soak_test.sh short|long` runs it.
2. The short mode is the ctest `SoakShort`, labelled `soak` and not `project`, so CI does not run it: it takes minutes of clock time and four fixed ports. No scheduled workflow was added. `SoakHarnessSelfTest` (label `project`) checks the judging rules.
3. Its thresholds (Runbook §12) are set to catch a leak or a loss on a shared host, not to measure: RSS growth projected over a day, a few fds or threads, a fourfold drift of the median round trip, bytes per request outside two thirds to one and a half times the start. The p99 drift is a warning only.
4. Rate-limit and backpressure refusals are recorded, not failures (the client is told); ITCH gaps on loopback UDP are not judged; reports to an absent session are not failures with the report store on (it replays them).
5. A report a kill -9 loses is a failure, now that a restart makes again those the store had not synced (lane reports below); the summary counts them. What else fails is an acked order missing from the journal, an order the journal holds that its owner was told had ended, a stream gap or duplicate, a drop copy that differs, or a book that differs from the reports.
6. `benchmarks/RealisticWorkload.h` is not reused: it pre-generates a fixed stream on one symbol with cancels only. The harness draws a similar mix online, with replaces, IOC, market, DAY and GTD orders, on several symbols.
7. A run of a day or more schedules the close for 23:58 UTC and the next day's open inside the run, so the market is closed for the rest of that night; the long run is best started just after midnight UTC on a weekday.
8. The soak found the order port closing a listen-only drop copy every minute; a drop copy is now exempt from the idle timeout, and TCP keepalive finds one whose peer has gone. Two client rules stay, in `include/TcpGateway.h` and Runbook §12: a participant's session that sends nothing for a minute is closed (it can send a heartbeat since lane edge), and a client drops the live reports it hears between its login and its resume's Ack, which the replay repeats.

**Lane ha** (high availability; the design and its model: `docs/HighAvailability.md` §13)
1. Replication is to be hand-written and held to `spec/ReplicatedJournal.tla`, not taken from NuRaft or braft: the journal is already the engine's total order with its own durability rules. **Confirmed by the author, 2026-12-22.**
2. Three nodes, the third a journal-only witness that votes and stores the journal and never trades. It may lead only to hand its records to an engine (a later decision of the same day, lane protocol 8). **Confirmed by the author, 2026-12-23.**
3. The operator triggers a promotion (`POST /promote`, which runs a vote); automatic elections are an optional last phase. Safety does not depend on the trigger: the model promotes any node at any moment. **Confirmed by the author, 2026-12-23.**
4. An ack waits until the record is durable on the primary and on one of two replicas; a primary without a quorum stops acking and never falls back to asynchronous replication by itself. **Confirmed by the author, 2026-12-23.**
5. A primary that hears of a newer term halts its order port and restarts as a replica, rather than rolling its book back. **Confirmed by the author, 2026-12-23.**
6. Execution reports are numbered in journal order (built, lane reports below) so every node derives the same streams and a client resumes against the new primary; this also lets a restart make again a report that was released but not stored. **Confirmed by the author, 2026-12-22.**
7. Market data starts a new MoldUDP64 session per term, from 1, with the snapshot service; subscribers may miss the old primary's last trade messages. Built in phase 3. **Confirmed by the author, 2026-12-24.**
8. Clients find the new primary through one floating address, so existing clients need no change. Built in phase 3. **Confirmed by the author, 2026-12-24.**
9. Phase 1, a warm standby with an asynchronous stream, ships with a stated loss window and requires killing the old primary before promoting; skipping it for the quorum phase is the alternative.
10. Cross-site disaster recovery stays outside the quorum (a later, asynchronous node with a stated loss window).

**Lane journal** (phase 0: journal format v4 and the term file)
1. A v3 journal stays v3 until the next checkpoint rather than being converted at boot, so the first run of a new build can still be undone; the first clean stop ends that, and there is no converter back.
2. Terms cost 16 bytes on every record, kept separate from the position in the file (`sequenceNumber`), rather than making the position the index: every reader of a position keeps working, and a missing checkpoint record is still caught.
3. A checkpoint's own records carry index 0: they describe a state and are not in the log.
4. The term file is `<journal>.term`, with no flag, and a missing one is taken as a first boot when the journal holds nothing above term 1. Once promotions exist (phase 1), a missing file should refuse instead unless the operator says the node is new.
5. A checkpoint that does not account for every entry appended is refused; `Journal::commitRewrite` used to discard what was appended in between (the engine never asked it to).

**Lane reports** (execution reports as a function of the journal)
1. A participant's reports are numbered in the order of the journal records behind them, and within a record in the order the book told them. The wire is unchanged: numbers stay dense per participant.
2. An update no record causes (a post-only or FOK refusal, a cancel of an unknown order) gets an `Outcome` record when a report store is open, so the journal grows by one record per refusal. The alternative, leaving such reports unnumbered, would lose them in a crash.
3. A stored report carries its record's timestamp, not the time the worker told it, so a replay makes the same bytes.
4. `Accepted` is told once the order's record stands, after any expiry that record's request recorded first; it used to be told before.
5. The store records its place with a mark at the end of each flush, not with an index on every report: the layout does not change, so an old store opens and an older build still reads a new one.
6. A checkpoint waits for the store, and is refused if the store has failed: a journal that grows is preferred to a report that cannot be made again.
7. A store and a journal that do not belong together are not reconciled by guesswork: the store is marked at the journal's end and logged, and the boot goes on.
8. With a store and a journal a full report queue spills to memory instead of dropping, since a dropped report would shift every later number.

**Lane edge**
1. The heartbeat's Ack keeps its place in request order, behind answers still waiting, rather than going out at once: it then says the requests before it are dealt with. The cost is that it is not a pure network ping: a journal sync that hangs delays it.
2. With participant auth on, nothing a connection sends before its login refreshes its idle clock, orders included (any byte did). It has 60 s from its accept to log in, a login frame sent byte by byte included.
3. Compose serves the admin port as TLS on 8443 through the existing sidecar and publishes it on the host's 127.0.0.1; `OB_ADMIN_PUBLISH` opens it to a monitoring host. Publishing plain 8080 on 127.0.0.1 would have been one word, but other containers on the network would still reach it, and the first operator to scrape it from another host would have put the token back on the wire. The cost: monitoring that used `http://HOST:8080` must change, and the admin port needs the sidecar up.
4. The admin service is in its own `deploy/tls/stunnel-admin.conf`, appended in the image, so a host that runs `stunnel.conf` by hand does not start exposing its admin port.
5. The sidecar's user is a fixed uid, 10001, and the engine's 10002, neither with a setting to change it: the operator gives it `server.key`. An upgrade that skips that leaves the sidecar restarting and order entry down, not open. The engine likewise refuses to start until a volume an older image wrote as root is given to it, once.
6. A new order refused under a live order's id no longer resets what the port remembers of the live one, and that memory is per symbol. A terminal report lost to a full queue leaves its entry until a restart, bounded by `gatewayReportsDropped`.

**Lane ops** (phase 1: the warm standby's flags, promotion, sidecars and failover test)
1. The confirmation of a promotion is the exact phrase `old primary is dead` as the request's body, rather than a flag or a JSON field: it cannot be sent by a retrying script that does not say it.
2. A promotion is refused while the old primary is still connected, with no override. After a power-off it waits until the link has timed out (Runbook §10).
3. A port without a token never promotes, so `--admin-no-auth` with `--standby-of` refuses to boot.
4. Each request to promote is synced to `<journal>.promotions` first; if that fails the node is not promoted.
5. The configuration hash also covers the rate limit, the order pool's size, the auction dwell and the credentials' users and ids. It leaves out secrets (they may be rotated one node at a time), the build version and whether there is a report store: the operator checks those.
6. A reload that changes the hash is refused whole while a standby is attached, a rate limit included. The alternative, applying it and letting the next handshake fail, would be found out during a failover.
7. `--standby-of` stays in force until the operator removes it, so a promoted node restarted with its old flags is a standby again and takes no orders: an outage rather than two primaries.
8. A primary that hears of a higher term says `DEPOSED` and sets a gauge; it does not stop itself. Phase 3 fences it.
9. The sidecars check the other node's name as well as the CA, and take TLS 1.3 only. A new CA for the cluster is one more thing to keep; reusing the participants' would let any of them read the journal.
10. The standby compose profile puts both nodes on one host: a rehearsal, not protection against losing the host.

**Lane standby** (phase 1: following, and the promotion itself)
1. A standby takes its own checkpoints at a primary's thresholds, between two batches, and none when it stops. The alternative, none until it is promoted, is simpler and lets its journal and its restart time grow without bound.
2. A journal that has followed a primary is marked (`<journal>.standby`) and refuses to start without `--standby-of` until it is promoted. A lost flag is then an outage, not a second primary in the old term.
3. A standby that differs from its primary stops, stays up to be looked at and cannot be promoted; it is made again from a copy. There is no override, so a primary lost in that time means restoring its journal.
4. A report store that cannot be written stops the standby too. Following without it would keep the books and lose the streams.
5. A promotion that fails after it let go of the link does not go back to following. Asked again, it goes on where it stopped, in the same term.
6. A store copied after its journal may hold reports of records the standby never gets. A promoted node keeps their numbers and goes on after them, so no number is used twice and a client can hold a report of a lost order.
7. A promoted node whose replication port cannot be opened is not promoted until it can. Trading without a standby instead is the alternative.
8. An incoming order that self-trade prevention shrank and that rests now tells its owner its new size, as the resting order's owner was already told. It is one more message to a client in that case.

**Lane link** (phase 1: shipping the journal)
1. The primary listens and the standby connects, so the standby is configured with one address and the primary with none.
2. Terms must be equal, not merely the standby's no higher: a standby made from a copy needs the term file too. A standby that adopted a higher term by itself is phase 2's.
3. The handshake also compares the content of the record at the standby's last index, which tells apart two nodes that each ran alone in term 1. It proves nothing about earlier records.
4. A checkpoint waits up to 5 s for a standby that is connected, or was less than 5 s ago, and is skipped if it is still behind, until the journal reaches 256 MiB; a standby away for longer holds nothing, so one that is down during a checkpoint, and lacks a record from before it, needs a copy. Holding for a disconnected standby up to the same cap would spare those copies, at the cost of a larger journal and a longer replay.
5. A primary that hears of a higher term logs it and reports it (`higherTermSeen`), and goes on: stopping itself is phase 2's. In phase 1 the operator has killed it first.
6. An idle shipper looks for new records once a millisecond, which adds up to that to the loss window.

**Lane protocol** (phase 2: the quorum)
1. A promotion that fails still costs the running primary its place: the candidate is in term T + 1, and the primary steps down when it hears of it. A pre-vote (phase 5) would avoid that. Until then, promote only the node whose journal is furthest, and only when the primary is to be replaced.
2. A primary ships what is already durable on it, so an order waits for the primary's sync and then the replica's. Shipping before the local sync would overlap the two; it needs a feed that is not the journal file, and a proof that a record cut from the primary never counts.
3. Every node with peers starts as a replica, so a cluster stopped as a whole needs one promotion to trade again.
4. A node that finds a committed record contradicted stops taking anything and needs an operator. It means a quorum was broken from outside: a journal copied by hand, a term file deleted.
5. A term is believed only from a node that names this cluster and is one of this node's peers. Its certificate is the sidecar's to check; nothing ties the certificate to the node id.
6. A witness's journal is never checkpointed, since it has no book to write one from, and grows until its node is replaced on an empty disk (Runbook §10).
7. A checkpoint waits for the commit index without exception, and for connected replicas until the journal reaches the size at which phase 1 stops waiting too. A replica behind the checkpoint is sent the primary's files (phase 4).
8. With two engines and a witness, a primary that dies may leave the witness ahead of the other engine, which the vote then refuses. The witness may be elected to hand its records over (the author's decision, 2026-12-23; `docs/HighAvailability.md` §4.1): it leads by the ordinary vote, writes only the record that starts its term, and gives way to any later term. Each step is an operator's promotion.

**Lane gate** (phase 2: nothing leaves above the commit index; `docs/HighAvailability.md` §5.2)
1. Market data waits for the quorum with the answers. A subscriber then hears of a trade one round trip later than from the local disk alone, and nothing at all while there is no quorum. Publishing at local durability instead would show trades that a failover undoes.
2. Without a quorum the primary goes on taking requests until 256 wait per session, or 2^18 events in all, and answers them if a quorum comes back. Refusing at once is the alternative; it would turn a short interruption into rejects.
3. With `--peers` the report store is required, because the order port knows a journal order only with it. The port refuses to open without one.
4. A deposed primary ends the process at once with exit code 75: no last checkpoint, no drain, and no answer to what was waiting. A client whose request was never answered asks the new primary.
5. The admin port's `/book`, `/auction` and `/audit` show the live book, which can be ahead of the commit index. They answer 503 on a deposed node.
6. `/readyz` says `no_quorum` after the commit index has stood still for one second with a record waiting. Nothing else depends on that second.
7. A replica that is told to cut a committed record stops and cannot be promoted. That can only be a broken quorum, so it is not followed.
8. A node of a quorum keeps its standby mark for good, so it does not start without `--peers`.
9. After a vote is won, `POST /promote` still answers false until a quorum has the new term's first record (up to 5 s for each call), and is asked again. The node opens nothing in between.
10. A session that waits longer than the idle timeout (60 s) is closed if it sends nothing, or if it has reached its 256 waiting answers and is no longer read, as with a stalled disk today. Its orders stand and commit if a quorum comes back; it learns of them from its report stream.

**Lane chaos** (phase 2: flags, faults, checker, traces)
1. With a witness, a failover can take two promotions: the witness often has the last acknowledged order before the other engine does, and the vote rightly refuses that engine. The witness is then promoted to hand its records on, and the engine after it. **Confirmed by the author, 2026-12-23**, both started by the operator. While a witness leads it is called `leading-witness`, never `primary`, and its `/readyz` is 503, so nothing routes orders to it.
2. `POST /promote` in a quorum asks for no confirmation phrase and does not refuse while the old primary is connected: the vote decides.
3. `--peers` lists the other nodes, not all of them, so a node cannot be given a list that leaves out who it is.
4. The number of nodes must be odd. Two would stop at the loss of either.
5. The fault proxy never reorders within a connection, because TCP does not. `QuorumModelTest` covers reordered messages.
6. The faults act on processes on one host, through loopback, not on containers: a stall, a signal and a cut are then exact in time, and the run needs no privileges. Clock jumps are not injected; the protocol reads no wall clock.
7. A commit index may be behind what could be committed. The model's `Commit` allows it, as every implementation does.
8. When a checkpoint has passed a node that was down, the node takes the primary's files (phase 4) and the summary says how often. The harness used to copy them, as an operator did.

**Phase 3** (clients and market data across a failover; `docs/HighAvailability.md` §11)
1. Every node that replicates names its feed's session by the term, a phase 1 pair too, so `--itch-session` is at most four characters there (six digits follow) and a longer one refuses to boot. The alternative, continuing one session, needs numbers derived from the journal and a store on every node.
2. Each term has its own sequence file and store, and nothing deletes the old ones.
3. A login's Ack carries the term in `sequenceId`, which was always 0 there. A client that ignores it works as before.
4. An order nobody answered is sent again only under a later term, by the client: the engine keeps no memory of finished order ids, so it cannot refuse a second use of one.
5. The floating address follows `/readyz` and keepalived elects nothing. A cut-off primary keeps it until an order has waited a second for the quorum.

**Phase 4** (catching up and replacing a node; `docs/HighAvailability.md` §5.5, §11)
1. A replica that a checkpoint has passed takes the primary's journal and report store by itself, whole, and ends with exit code 75 to start on them. A copy that breaks starts again from the beginning. Exchanging the books of a running engine is the alternative. **Confirmed by the author, 2026-12-24.**
2. A node that finds neither journal nor term file takes its disk for a lost one, and neither votes nor counts until both others have answered and it has what the primary has. So a new cluster's first promotion waits for all three nodes. A flag for the first start would avoid that, and lose acknowledged orders if it were set on a replaced node. **Confirmed by the author, 2026-12-24.**
3. A replaced node keeps its node id. The set of nodes is still fixed by `--peers` and changes only with a restart of all.

---

## 10. Known gaps

Open on this commit.

**Matching**
- An order the uncross does not reach rests into Continuous with its minimum quantity unmet and can execute below it as a maker (MEDIUM).
- Released LOC orders left unfilled at the close are cancelled last released first, not in arrival order, and a removal moves the last one into the gap (LOW). Matching is unaffected. The order numbers the cancels, and replay makes them again from the cross's record, so changing it needs a journal version that says which order applies.
- A notional cap values an order once, at admission. A Stop or MIT that elects later is not valued again and can cost more than the cap by then. (`OrderEngine` sets no notional caps.)
- A journal written before market orders were valued without the expired quotes can hold a buy that passed a participant's notional cap on an expired ask. Replay values it without that ask, so with the same cap it can refuse it, which stops the boot. (Library only, as above.)
- Pro-rata and market-maker roles cannot be enabled in the binary.

**Order entry**
- Without `--report-store` reports to an absent session are lost. With it: a store deleted after a checkpoint cannot be made again, a journal replaced by a copy of itself that went on by itself, or by one written before journals had a number of their own, is noticed at a restart only if it ends before the store's last mark, and a replica started from a checkpoint would need each stream's count to number on (lane reports); a lockstep client still waits for about two syncs per order (below, lane pipeline).
- Admin reads of a book (`/book`, `/audit`, `/auction`, `/otr`) take that book's lock and wait for the request its worker is running, but for none queued behind it. Under `--journal-sync immediate` that request includes its disk sync, and an expiry sweep includes one per order it expires. The admin port serves one request at a time, the health probes aside. Measured only on a Mac (`benchmarks/AdminReadBenchmark`). A read of a book whose worker is stuck inside a request is given up after 5 seconds with 503 `book_busy`, and the next reads of that book are refused at once until the worker is back.
- Refusal and "no such order" updates from the engine carry sequence id 0.
- One MPSC queue serves all workers. A report goes straight to its participant's sessions, but each pass of the event loop still looks at every session (idle check, slow readers, replays).
- Without `--report-store`, a client owed more than 1 MiB of reports at once (thousands of orders sent without waiting, or a kill of very many) is disconnected although it was reading, and those reports are lost to it. With the store it is sent them as it reads (Runbook §8).

**Durability**
- Under GroupCommit (`OrderEngine`'s default since lane pipeline, and the library's) a batch whose write or sync fails is cut whole, and the operations in it stay applied in memory until restart (LOW: contained by the halt freeze, answered Error, and dropped by the restart).
- Only one write-and-fdatasync chain can be outstanding under GroupCommit (`PERF-4`). The other workers append while it runs and share the next one <!-- claim:journal-shared-sync -->; on an io_uring build they still wait for it under the journal's mutex.
- Concurrent synchronous submitters can journal out of apply order (`JOURNAL-8`, library sync mode).
- A report store whose file is removed or replaced while the engine runs fails the store within a second: every request is refused, and no checkpoint is written (Runbook §8). An idle standby, replica or witness whose journal's file is removed or replaced halts within about a second, lets go of its primary and is not promoted; only a restart on the right file ends that (Runbook §10). <!-- claim:standby-journal-file --> A replica or witness that cannot reach its peers' hosts can take some seconds longer. If the file cannot be put back and the journal has been checkpointed, the reports stored before are lost.
- Kill-switch throttle credit is not persisted.

**Order port pipeline (lane pipeline)**
- All workers share one journal file and one sync at a time. The sync runs outside the journal's mutex, so more workers mean more records per sync, not more syncs at once. A journal per worker is the next step, and would need a rule for the order of records across files.
- A session's answers are in request order, so a session whose requests span workers waits for its slowest (head-of-line); a report may pass a later request's answer.
- A kill switch is not answered while one worker is stuck, nor is anything its session sent after it; other sessions go on (§9, lane pipeline 10). The operator's `POST /controls` waits 5 seconds for a stuck worker or journal, then answers 202 and frees the admin port: a blocked participant is refused from the start, the other workers have cancelled, and a block's answer names the workers that have not. Asked again, it answers 200 once every book is swept and the change is on disk. Until then that participant cannot be unblocked (409).
- With `--report-store`, the store's sync now overlaps the next request's journal sync, and on the disks measured the two contend: on the Mac measured a lockstep client with the store still waits about two syncs per order, as before, and under `--journal-sync immediate` a pipelining one is slower than before (Runbook §8).
- A session whose reads are paused (256 answers waiting) is dropped at once when its connection is reset. A client that closed without a reset cannot be told from one that only ended its sending side, so it is found when something is sent to it, when it is read again, or by the idle timeout.
- `stop()` gives up on a worker that finishes nothing for 60 seconds, or on a report-store sync that takes that long, and `OrderEngine` then exits 1 without a final checkpoint (Runbook §5). A running engine is not stopped: a worker, store sync or checkpoint that gets no further for a minute is printed, logged and alerted. What follows the drain, the final checkpoint above all, has two minutes; past them it exits 1 as well. A worker that sticks while a checkpoint takes its copy holds the others for 5 seconds, after which the checkpoint gives up.

**Market data (ITCH)**
- Trade messages a primary had not sent when it died are never published (the books and the report streams have the trades).
- No conflated (top-of-book) feed.
- The UDP re-request server answers whatever source address a request carries, so on a routable address it is an amplifier unless the network filters spoofed sources (MatchingRules Rule 13.8). What it sends is budgeted, 0.75 MB/s to one address and 3 MB/s in all, but a forger can use up a subscriber's budget or everybody's. It binds loopback by default. It has no "unavailable" answer: a range it does not hold gets nothing.
- Without `--itch-store` the re-request window is the last 65536 messages of the engine life, in memory; with it the store is never trimmed (it grows with every message; Runbook §8) and starting a new session means removing it with the sequence file.
- Both lines of the feed leave from one thread, A then B. A card that takes nothing costs its own line datagrams, which are counted, and holds neither the other line nor the order port (`scripts/two_line_feed_test.py`, in CI). That test's two networks are on one host: two lines have never run on two real ones.
- `/orderbook_md` republishes a book only after the gateway dropped one of its reports: a reader lapped by the ring has no snapshot to ask for, and a republished snapshot carries no last trade.
- The ITCH messages of a scheduled transition are tested on a test-only build of the same `main.cpp` with a fixed session clock (`OrderEngineItchFeedTest`). The shipped binary's own clock is tested without the feed, through the real time (`EngineSessionClockTest`); on a weekend that test can only check that nothing fires.

**Transport security (lane tls)**
- The engine's admin port is plain HTTP, on loopback unless `--admin-bind` widens it, in the Docker image too. Compose puts TLS in front of it. A k8s `httpGet` probe needs it widened, and then whoever reads the pod network's traffic can read the bearer token of a request sent there.
- Between the sidecar and the engine the order flow is plaintext on the host's loopback: anyone who can read the host's loopback traffic (root, or a process in the container's namespace) can read logins and orders.
- The SoupBinTCP ports take a binding off loopback without an opt-out (public data, no password checked); a client that fills the login's password field anyway sends it in the clear.
- Revoking a certificate shuts out new connections; a session already open stays until the sidecar restarts. The revocation list is renewed by hand, and past its date everyone is refused.
- The address that ties a certificate to an account means something only if nothing else on the engine's host can connect to the order port: any process there can use any loopback address.
- `GatewayTlsSidecarTest` runs only where stunnel is installed: CI's io_uring lane, not macOS or the sanitizer lanes. CI's compose job runs the sidecar's image, without mTLS.
- TLS 1.0 and 1.1 are refused by the config's `sslVersionMin` and also by Ubuntu 24.04's OpenSSL defaults, so the test of that half would pass without the config line; the cipher half is the config's alone.

**Configuration and deployment**
- The structured log is written by a thread of its own, so a log nobody reads does not hold trading. The plain-text lines are written by the thread that prints them: with stdout or stderr stuck, the main loop (alerts, reloads, the stop) and an admin control's `[Controls]` line wait for it.
- Per-instrument tick and lot sizes are not supported (fixed 0.0001 tick).
- CI's compose job hears the ITCH feed by multicast on the compose network, over a stop and a start, and recovers it from the re-request and snapshot ports. All of it is on one host: Docker's bridge does not carry the group to another.

**Performance and measurement**
- One benchmark run, on a shared hosted VM (§5): no bare-metal run, and no before-and-after on one machine for this round's changes.
- The A/B gate times seven workloads. Five run inside the engine on one symbol and one thread (adds; adds and cancels; two 8,000-order queues; an ITCH publisher on the book; a journal under group commit, its file in memory); the deep queues' P99 is held only to +100%, because it moves by up to 45% on unchanged code. Two are a client of the `OrderEngine` binary over loopback TCP, timed from sending an order to reading its answer: one session with one request at a time, and four sessions on four symbols and two workers with eight in flight each (they share a login, so each is also sent the others' reports).
- The order-port limits are wide, because hosted machines are noisy: P50 +15% and P99 +30% for one session, P90 +10% and P99 +25% for four, whose P50 is only reported (identical builds differed by up to 33%). A spin of 20 µs added to every order moved a gated number past its limit on each of six machines; 5 µs or less can pass. These are comparisons of two builds on one shared machine, not speeds to quote.
- No gate times a real disk: with the journal on a hosted runner's own disk, identical builds differed by up to 31% at P50. Nor does one time the TLS sidecar, a network between client and engine, the report store or replication.
- The `perf` counters in that run are whole-process totals for one path each (`perf-prod-*.txt`), which include order generation and warm-up; no per-order figure is derived from them.
- Running all HonestBenchmark paths in one process has an order effect; `--only` runs one path per process.

**Formal methods**
- Trace validation is sampled, limited to limit orders and their amendments, and drives `OrderBook` only.

**High availability (lane ha)**
- Losing the primary's host stops trading until somebody promotes another node: nothing elects one by itself. In a quorum (`--peers`) no acknowledged order is lost by it, and with a witness it can take two promotions (Runbook §10). In a pair, orders acknowledged and not yet shipped are lost and nothing but the operator stops the old primary. Without either, trading stops until the journal is recovered on another machine. In a pair, a standby behind a checkpoint, or new, is copied by hand. In a quorum one disk may be lost at a time: two empty nodes wait for each other until an operator copies the third's files. Which nodes there are changes only with a restart of all (`docs/HighAvailability.md` §11).

**Research**
- The BCS paper's Exp 4 does not reproduce on the current engine, and its headline is gross of fees (§8).

---

## 11. Verification record of this branch

The first two blocks were run by hand on one machine; the third is CI.

**At `a48cc27`, the commit this document describes:**
- macOS (Apple clang, Release), full suite: 715/715; `WorkerPinTest` skips by design on macOS.
- Linux (`ubuntu:24.04` container, GCC 13), all four lanes:
  - Release: 715/715.
  - ThreadSanitizer: 714/714.
  - Fault injection: 714/714.
  - ASan/UBSan: 710/710 through ctest, plus five tests that time out in this slow container and pass when run directly without a time limit (`PropertyTest`, `CheckpointEquivalenceTest`, `SessionControlRaceTest`, `MarketDataTornReadTest`, `AdminServerEndpointsTest`).
- After `a48cc27`: one added test case (`7214ac6`, the reopen-trips-the-breaker restart in `CheckpointCompleteStateTest`), which passes on macOS and under ASan/UBSan on Linux, and edits to this document. No source file changed before the pull request.

**What integration and the Linux lanes caught on the way** (each fixed before the run above):
- a client that reset its connection killed the engine with `SIGPIPE` (on `main` too; missed by the review);
- a data race on the OCO event list between a session-end sweep and the book's worker, introduced by this round's own OCO fix;
- references bound to misaligned fields of packed structs in two places (the gateway's request handling, the kill-switch restore), which UBSan aborts on;
- a latched trailing stop losing its trail reference across a checkpoint, found when the equivalence test was also run with a tight price band;
- two tests that were wrong rather than the engine: a lock-order report caused by stack address reuse, and a race in the "nothing ahead of the journal" test, which failed in 248 of 400 loaded runs before its fix and in 0 of 300 after (a diagnostic build showed no trade ever reached the feed early).

**CI, on the pull request to `main`:**
- At `88b8e32`: `ci.yml` (macOS Release, Ubuntu Debug Sanitizers, Fault Injection, io_uring Journal, Lean Mode, Release Latency Gate, libFuzzer, Wide Differential Fuzz, Docker image, Runbook smoke), `tla.yml` and `benchmark-gate.yml` passed. Of the two ThreadSanitizer runs of that commit, one passed and one timed out in `AdminServerEndpointsTest`.
- The timeout was a test that could not finish on a slow runner, not a race. Under TSan a saturated worker hands the book's lock to the admin thread rarely, so a fixed number of scrapes that took seconds on one runner passed the limit on another. The test now runs a minimum number of scrapes and then stops at a time budget (`1bd383c`); in a container held to two CPUs with competing load it finishes inside the budget with no TSan report.
- The two earlier failures were in the TLA+ job's own setup and are described in §6.

**After the pull request:**
- At `5f882f7`, the pull request's head: all 27 checks passed, both ThreadSanitizer runs among them.
- Merged to `main` as `71b332f`, whose tree is identical to `5f882f7`; `ci.yml` and `tla.yml` passed on the merge commit.
- `bench-x86.yml` was dispatched once on `main` at `71b332f` (run 44027950500): every step exited 0 (§5).
- On the pull request that landed that run, the fuzzer job (`fuzz_gateway_engine`, ten minutes per CI run) found a signed overflow in `OrderBook::printBand`. For a reference price near the top of the 64-bit range, the reference plus the band's half-width passed the largest price. That is undefined behaviour; in a plain build the edge wrapped below zero, so a print at the reference itself tripped the breaker. A client could reach it with two crossing orders at such a price. The edge now saturates (`8f96fc0`), `PrintBandTest` has the case, and the fuzzer's input replays clean under ASan and UBSan. The fuzzer had passed on every earlier run of this code, so ten minutes of it is a sample, not a proof. The benchmark run predates the fix, which adds one comparison to each band computation.
- **Not done:** a benchmark on bare metal; a benchmark of the two commits on one machine.

---

## 12. File structure

```
include/        90 headers
src/            14 sources; main.cpp is OrderEngine
tests/          test sources, shell tests of the real binary, CTest registrations
benchmarks/     HonestBenchmark, RealisticFlow, CoordinatedOmission, ColdCache,
                SustainedLoadTest and others
fuzz/           fuzz_gateway_engine, fuzz_replication_frames (libFuzzer) and a
                standalone driver
spec/           10 TLA+ specifications, their broken configurations, trace module
tools/          journal replay CLI, journal mutation fuzzer, ITCH replay, time machine
config/         engine.conf.example
docs/           Runbook, MatchingRules, Compliance, Verification, CLAIMS,
                PERF_SOURCES, CapacityPlanning, ProductionReadiness, OSTuning, BUILD
bcs_research/   Python research on the engine via pybind11 (§8)
```
