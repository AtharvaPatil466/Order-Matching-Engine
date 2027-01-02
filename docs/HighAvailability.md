# High availability with a replicated journal: design

**Status.** Phases 0 to 4 are built (§11): a pair with one asynchronous standby, or a quorum of three that acknowledges an order once two disks have it, whose clients follow a failover and whose nodes catch up by themselves. Both are promoted by hand. This document chooses how a second and third node would take over without losing an acknowledged order, says what each choice costs, and splits the work into phases a lane can each finish. The protocol it recommends is specified in `spec/ReplicatedJournal.tla` and checked by TLC in `.github/workflows/tla.yml` (§10). Written 2026-12-14 against `main` at `e9ac5e2` (PR #7 merged); the model was re-run on 2026-12-22, still against `e9ac5e2`.

Each section gives a recommendation and the alternatives. Where a choice is the author's, it is listed in §13 and in Project_Overview.md §9 ("Lane ha").

---

## 1. Summary

| Question | Recommendation | Main alternative |
|---|---|---|
| How many nodes | Three in one site: two engine nodes and a journal-only witness (or three engine nodes) | Two nodes, asynchronous, the operator killing the old primary by hand (phase 1 only) |
| What is replicated | Journal records, in journal order, with a term and a global index on each | Book snapshots; the report store as a second stream |
| When an order is acked | Once its record is durable on the primary and on one replica (two of three) | On all replicas; on the primary only (asynchronous) |
| Who decides failover | The operator, through a `promote` command that runs a vote | A timer inside the engine (Raft elections); an etcd/ZooKeeper lease |
| How a deposed primary is stopped | A durable term on every node; replicas refuse a lower term, so the old primary can never assemble a quorum again; no clock is trusted | Leases (need bounded clock drift); STONITH alone |
| Library or hand-written | Hand-written, small, held to the TLA+ spec | NuRaft (C++, Apache-2.0) |
| Execution reports across a failover | Numbered in journal order, so every node derives the same streams and a client resumes against the new primary | Replicate the report store |
| Market data across a failover | A new MoldUDP64 session per term, from sequence 1, with the snapshot service | Continue the old session's numbers (needs them derived from the journal too) |
| Clients | One floating address moved at promotion; resume reports after the last number seen; resend only what the stream shows never arrived | A list of addresses tried in order |

What it costs (§9): one network round trip plus the replica's sync, overlapped with the primary's own sync, per batch of orders. On a server with a fast disk and a same-rack link that is tens of microseconds per batch; across sites it is at least the propagation delay (about 0.5 ms for 50 km of fibre).

---

## 2. Where this starts

**The engine.** One process journals every request before it changes a book (PR #6), so the journal alone determines the book: replay reads no clock after a record, and the engine's own cancels (expiry, kill, session end) are journaled first. The order port acks once the request's record is durable; the pipeline lane is moving that to "release the ack when the request's step end is durable", with group commit. Execution reports and market data leave only after the record behind them is durable, and with `--report-store` after their own store record is durable. Order entry is TLS through a stunnel sidecar in front of a loopback port (PR #7).

**What was deleted, and why.** The engine had primary/backup replication until November 2026 (`02f5ebf`, `cfd8740`, `e766f39`, `04e6f19`, `199ed68`, `42342a5`). The audit found, and this design answers:

| Finding | What went wrong | Answer here | Checked by |
|---|---|---|---|
| REPL-1 | No fencing of a deposed primary | Durable term; replicas refuse a lower term; an ack needs a quorum, so a primary the quorum has left cannot ack (§5.3) | `DeposedCannotAck`, broken cfg `ReplicatedJournalBrokenFence` |
| REPL-2 | A promoted backup kept applying the old primary's stream | Every record carries its term; a node that has moved to term T refuses anything from a lower term, and a primary takes no appends at all (§5.4) | `AckedSurvives`, `ReplicatedJournalBrokenOldStream` |
| REPL-3 | A send blocked the journal commit path | Replication runs on its own thread and reads the journal file; a worker never waits on the network, only the release of acks does (§5.2) | Design and phase-2 test (`ReplicationNeverBlocksWorkerTest`); not a TLA+ property |
| REPL-4 | Resync only added orders | A replica cuts a divergent suffix of its journal before it takes the primary's entries, and applies only committed entries, so its book never holds one that is cut (§5.5) | `ResyncedPrefix`, `ReplicatedJournalBrokenResync` |
| — | Unauthenticated replication port | Mutual TLS through the sidecar pattern of PR #7, a cluster id and a config hash in the handshake (§8) | Phase-1 test |
| — | Acks did not wait for the backup | Ack when durable on a quorum, durability counted only from what the replica has synced (§5.2) | `AckedOnQuorum`, `ReplicatedJournalBrokenAck` |
| — | A lease epoch a restart could regress | The term is written to its own file with write, sync, rename and directory sync before it is used, like the ITCH sequence file (§5.3) | `OneAckerPerTerm`, `ReplicatedJournalBrokenEpoch` |
| — | Split brain when a backup was merely slow | No timing is trusted; a promotion may happen while the old primary is alive and slow, and the model lets it happen at any moment (§3) | Every property, with witness `ReplicatedJournalWitnessDeposed` |

The old `Replication.tla` passed only because its backup could never promote under either config (`eb26992`). The new spec has witness configs that must fail, proving that promotion, acks after a failover, a deposed primary writing, and a resync that cuts a suffix all happen in the checked behaviours (§10).

---

## 3. Fault model

**What fails.** A process (crash, `kill -9`, a hang), a host (power, kernel), a disk (lost or unwritable; a halted journal), the network (any partition, asymmetric included; messages lost, delayed, duplicated or reordered), and a node that is merely slow (a disk stall, a stopped VM, CPU starvation) for any length of time.

**How many at once.** Safety (no acked order lost, no two nodes acking in one term, no book that must be undone) holds under any number and sequence of crashes, restarts and partitions, provided no quorum's disks are lost: with three nodes, at most one node's journal may be destroyed. Availability needs a quorum (two of three) up and connected; with one node down or cut off the other two go on, with two down the survivor stops acking and waits for the operator. That is the choice Eurex makes for a double failure of a central component ("not prepared to automatically handle the simultaneous failure of primary and standby partner", T7 Incident Handling Guide v5.9 §2).

**Clocks.** None is trusted for safety. No lease, no "the old primary has surely stopped by now": a deposed primary is stopped by what the other nodes refuse, not by time. Timeouts exist only to suggest a failover to the operator (or, in the optional phase 5, to start one), and a wrong timeout costs availability, never correctness. Alternative: leader leases with a bounded clock drift (what the deleted design used, and Raft's optional lease reads); rejected, because the engine needs no reads that a lease would make cheaper (every read that matters goes through the journal), and a lease is exactly what failed when the backup was slow.

**Not covered.** Corruption that passes the CRC (a node that lies); losing a majority's disks; losing the site (all three nodes in one site; cross-site is a later choice, §9); an operator who copies journals by hand around the term check; bugs in the kernel's or the drive's durability (an `fdatasync` that lies).

---

## 4. Topology and who decides failover

### 4.1 Nodes

**Recommended: three nodes, one primary.** A quorum is two, so the primary plus the faster of two replicas acks an order, and one node can be lost without stopping. The third node can be a **journal-only witness**: it stores and syncs the journal and votes, but runs no engine and never trades. That costs a disk and a modest host, not a second matching server.

> **With a witness, losing the primary can take two promotions** (found by the chaos suite, 2026-12-23; the author's decision of that day). A record acked by the primary and the witness may not be on the other engine yet. If the primary dies then, the vote refuses that engine, as it must. The operator then promotes the witness, by the ordinary vote: it adds nothing but its term's start record, opens no port, and ships what the engine lacks. Once the engine has every record, the operator promotes the engine; the witness votes for it and is a witness again, without a restart. No acked order is lost, and nothing trades in between. Promoting the engine too early is refused, and costs the witness its lead: promote the witness again. Three engines need none of this.

**Alternatives.**
- *Two nodes, synchronous, operator fencing*: every ack waits for the standby, and the standby promotes itself when the operator says so. Safe (the old primary needs the standby for every ack, and the standby refuses it once promoted), but the new primary then has no replica and must either stop acking or be switched to "alone", which is a membership change that must itself be fenced. Two nodes are where every "semi-synchronous with fallback" design has lost data; this design does not offer an automatic fallback.
- *Two nodes, asynchronous*: phase 1 (§11). Useful (a warm standby instead of a restore), but an acked order inside the replication lag is lost at a failover, and the operator must kill the old primary before promoting.
- *Five nodes*: tolerates two failures; costs a slower quorum (the third-fastest of five). Not needed for one site.

### 4.2 Who decides

The protocol's safety does not depend on who triggers a promotion: the spec lets any node be promoted at any moment, including while the old primary runs. So this is a choice about availability and operations.

| Trigger | How | For | Against |
|---|---|---|---|
| **Operator** (recommended first) | `POST /promote` on a node's admin port; the node asks every node for a vote and needs a quorum | No false failover; a human sees the market state first (a promotion is a market event: §6); matches venue practice for central components | Minutes of downtime: detection, decision, the command |
| External arbiter (etcd, ZooKeeper) | A lease in the arbiter names the primary; its revision is the term | Automatic; the arbiter's quorum is someone else's code | A three-node arbiter cluster to run; the arbiter cannot stop a deposed primary's writes, so the replicas must still refuse old terms (the fencing here is needed anyway); a lease brings clocks back |
| Consensus in the engine (Raft timers) | A replica that hears nothing for a timeout starts an election; pre-vote and priorities avoid needless ones | Automatic, no extra service | A slow primary (a disk stall) triggers a failover, which is safe but is a market reset for clients (§6, §7); tuning |

**Recommendation.** Operator promotion through a vote for phases 2 to 4, automatic elections as an option in phase 5, once the chaos suite has run the manual path for a while. The vote is the same code either way, so phase 5 adds a trigger, not a protocol.

### 4.3 Library or hand-written

| Option | What it is | What adopting it costs here |
|---|---|---|
| **NuRaft** (eBay; Apache-2.0; C++) | Raft core with pre-vote, leadership expiry, election priority (priority 0 never leads, which fits a witness), custom quorum sizes, asynchronous replication, TLS; Asio for networking and timers (a git submodule), OpenSSL for TLS. The user supplies the log store, the state machine and the state manager. ClickHouse maintains a fork for ClickHouse Keeper | The engine's journal would have to become NuRaft's log store (its CRC records, torn-tail rule, checkpoint rewrite and halt freeze reimplemented behind that interface) or be replaced by it; a second thread pool and RPC stack inside the matching process; NuRaft's commit callback feeding the workers; Asio and OpenSSL in the binary (PR #7 deliberately kept OpenSSL out of the engine) |
| braft (Baidu; Apache-2.0; C++) | Raft on brpc, used widely inside Baidu | brpc and its stack (its own bthread scheduler next to pinned matching threads); heavier than NuRaft for the same gap |
| Aeron Cluster (Real Logic; Apache-2.0) | Raft-replicated log feeding a deterministic service, egress from the leader only: the architecture this design converges to | The consensus module is Java: adopting it means moving the engine into its process model |
| **Hand-written** (recommended) | The log half of Raft (terms, log matching, quorum commit, suffix truncation) plus a vote, over the existing journal | Perhaps 1,500 to 2,500 lines and their tests across phases 0 to 4; the risk is exactly the deleted design's, so it is held to the spec (§10), to trace validation against the spec (phase 2) and to a chaos suite (§11) |

**Recommendation: hand-written**, because the journal is already the engine's single total order with its own, tested durability rules, and the engine needs neither dynamic membership nor a general snapshot-install API. NuRaft is the fallback if automatic elections and membership change become requirements. Decision for the author (§13).

### 4.4 What venues publish

- **Eurex / Deutsche Börse T7** (Incident Handling Guide v5.9, T7 release 14.1, March 2026): the system runs in two backend rooms, and each central component (persistency layer, matching engine, T7 Entry Service) has a standby partner in the other room. A matching engine failover "is not transparent but always implies a Market Reset": the secondary "will take over by loading the persistent orders from the persistency layer", non-persistent orders and quotes are deleted, the order book is restated to participants, and "some of the actions prior to a failure of the Matching Engine may have triggered a preliminary acknowledgement to the trading participant but may not have been persisted". The market data feeds restart with sequence numbers reset to 1 and a new source address (EOBI, EMDI, MDI). For a combined gateway and matching engine, sessions are disconnected and order maintenance opens after a configurable 30 s. A double failure needs "manual interception from T7 operations", with at least 15 minutes before trading resumes. Legally binding executions are only those on the Trade Capture stream (§3.4.4, §3.5, §3.8, §3.11).
- **CME Globex iLink** (Client Systems Wiki, read in excerpts only): order-entry gateways have a designated primary and backup host; during a gateway failover a Technical Pause lets customers cancel, and messages not processed during the failover are replayed and rejected, cancels excepted. Not verified beyond the excerpts.
- **LMAX** (Fowler, "The LMAX Architecture", 2011): every input event is journaled and broadcast to follower nodes, which run the same deterministic business logic with their output ignored; when the leader's heartbeat is lost another node becomes leader.
- **Nasdaq INET, LSEG Millennium**: no primary public source on their failover was found; nothing here relies on second-hand descriptions of them.

What this design takes from them: a hot standby fed the same sequenced input (LMAX, Aeron), a non-transparent failover that clients must resynchronise after (T7), sequence numbers that restart with a new session identity rather than continue (T7), and manual handling where a quorum is lost (T7). Where it is stricter than T7: there is no "preliminary acknowledgement" here; an ack means durable on two nodes, so nothing a client was told is lost in a failover.

---

## 5. The protocol

### 5.1 The replicated unit

**Journal records.** Since PR #6 the journal alone determines the book: a replica that applies committed records in order holds the primary's book, its trade ids (`Counters` records), its kill switches, its session states and its positions (`Position` records). No book snapshot needs to be shipped in normal operation.

Two things the journal did not have when this was written, both phase 0 and both in it since format v4 (`include/Journal.h`; a checkpoint's own records carry index 0, and the file header the index and term it covers):
- **A global index that survives a checkpoint.** `JournalEntry::sequenceNumber` counts from 1 in each file, and a checkpoint renumbers its records (`include/Journal.h`, `tail[i].sequenceNumber = preparedRecords_ + i + 1`). Replication needs a position that means the same record on every node. Format v4 adds a **term** and a **log index** to each record (inside the CRC); a checkpoint records the index and term it covers, and the records after it continue the index. A v3 file reads as term 0 with index = position.
- **A term per record.** It tells two nodes' journals apart where they diverged (the consistency check, §5.2) and lets a node refuse a stale stream (§5.4).

**Determinism is a requirement, not an assumption.** Phase 0 added `ReportDeterminismTest`, which feeds one engine's journal to a second engine with events on and requires the same events, byte for byte, in the same per-participant order (§6.2).

Alternatives: ship book snapshots (large, and the old add-only resync shows how easily a snapshot path drifts from the live one); ship the order port's input (the requests before matching): not enough, because the engine's own cancels and session transitions are decided on the primary's clock and must be journaled anyway.

### 5.2 The write path and the ack rule

1. A worker writes the record (with the primary's term and the next index) to the local journal and applies it to the book, as today.
2. A **replication thread** per replica reads records from the journal file (page cache) and sends them in order over one connection, each batch tagged with the term and the index and term of the record before it. It never runs on a worker or on the order port's event thread; a slow replica fills nothing but its own send window, and the file is the buffer (REPL-3).
3. A replica checks the term (§5.3) and that its journal holds the previous record with the same term. If not, it answers with its own last index and term, and the primary resends from earlier. If its journal has a different record at the new index, it cuts its journal there (a durable truncation: `ftruncate` and sync, before anything is written after it), writes the records, syncs once, and acknowledges `(term, highest index durable and matching)`.
4. The primary's **commit index** is the highest index of its own term that is durable on itself and acknowledged by enough replicas to make a quorum; everything up to it is committed. Records of an earlier term are committed by committing a later one of the primary's own term (Raft §5.4.2), which is why a new primary first writes a term-start record.
5. The order port releases the ack for a request, and its reports and market data, once the commit index passes the request's last record. This is the pipeline lane's durable point with one variable changed: "durable locally" becomes "committed".

**How the node holds it back** (built, lane gate of phase 2; `TcpGateway::releasePoint`). Answers, execution reports, drop copies and every market-data feed already left through one place, the order port's event thread, in journal order. That place now reads min(durable here, committed) where it read "durable here".

- *What holds it:* the queues of that thread, per worker, in memory. The books are not held: workers go on, and the admin port's view of a book shows what is not yet committed.
- *What bounds it:* a session is not read past 256 requests that wait for their answer, as with a stalled disk; and once 2^18 events and answers wait in all (sessions that leave and come back), new requests are refused with `QueueBackpressure`.
- *What a market-data subscriber sees without a quorum:* a quiet feed. No message leaves and no sequence number is used; the heartbeats go on with the same next number, so it is neither a gap nor a dead line. Retransmission and snapshots hold only what was sent. Once a quorum is back the messages follow, in order.
- *A checkpoint* waits up to 5 s for the commit index to pass what it covers, and is skipped if it does not (§5.5). A stop waits as long, twice, then answers nobody who still waits.
- *A refusal that has no record* (a field that is wrong, a limit, a kill switch) is answered at once, as it promises nothing. Its reason can rest on orders that are not committed yet.
- *A replica* writes and syncs what it is sent, and applies, stores the reports of, and checkpoints only what is committed, reading it back from its own journal. After a restart that is the checkpoint alone, until a primary says more.

**The rule: an order is acked only once its record is durable on the primary and on k replicas, with k + 1 a majority.** With three nodes, k = 1.

| Ack rule | Lost on a failover | Stops acking when | Latency |
|---|---|---|---|
| Primary only (asynchronous) | Everything in the replication lag | Never | One local sync |
| **Majority (k = 1 of 2)** (recommended) | Nothing | Two of three nodes are down or cut off | max(local sync, round trip + the faster replica's sync) |
| All replicas (k = 2 of 2) | Nothing | Any replica is down | max(local sync, round trip + the slower replica's sync) |

A primary that cannot reach a quorum **stops acking**; it does not fall back to asynchronous replication on its own. Requests wait and then time out at the client, as with a stalled disk today. Running alone is an operator action that changes membership (phase 4) and is itself a term change.

### 5.3 Fencing: a durable term, no clocks

- Each node keeps its **term** in its own small file, changed only by write, sync, rename and directory sync (the `ItchVenueFeed` sequence-file pattern). A term is used only after it is durable; a restart reads it back and never derives it from the journal (deriving it is the broken variant `volatile_term`: a restarted node votes twice in one term and two primaries ack in it).
- A node refuses any append, and any vote request, from a lower term, and answers with its own. A primary that hears a higher term **stops**: its order port refuses every request (as a halted journal does), answers nothing that was waiting, and the process ends at once with exit code 75 for its supervisor to restart it as a replica, because its book may hold records that will be cut. It takes no last checkpoint and stores no last report, for the same reason.
- Why that stops a deposed primary without any clock: to ack, it needs a quorum to hold its record in its term; the promotion that replaced it moved a quorum to a higher term before the new primary did anything; two quorums share a node; that node refuses. So once a newer term exists, nothing the old primary writes can be acked. It may still apply orders to its own book in memory, but nothing leaves it: no ack, no report, no market data (they wait for the commit index). The spec checks exactly this (`DeposedCannotAck`) with promotions allowed while the old primary runs.
- STONITH (power off the old host) remains good practice, not a requirement, from phase 2 on. In phase 1 (asynchronous, two nodes) it **is** required.

### 5.4 Promotion

`POST /promote` on node C (phase 2; admin token required):
1. C picks term T = one more than the highest term it knows, writes it durably, and asks every node for a vote: `(T, C's last index, C's last term)`.
2. A node grants only if T is higher than its term and C's journal is at least as up to date as its own (higher last term, or the same last term and at least as long); it writes T durably before it answers. A primary that grants steps down and restarts.
3. With grants from a quorum (C included), C is primary of term T. It **keeps its whole journal** (it cuts nothing), replays it to the end, writes a term-start record, and opens the order port. Records of earlier terms it holds become committed when the term-start record does.
4. C stops being a replica the moment it moved to T: any record from a lower term is refused (REPL-2). The spec's broken variant `keeps_old_stream` lets a promoted node take the old primary's records, and TLC shows an acked entry being cut from the new primary's journal.

If no quorum grants, C stays a replica in term T; a later promotion uses a higher term.

### 5.5 Rejoin and resync

- **A replica with a divergent suffix** (it took records the new primary never had, or it is the deposed primary) cuts them during the consistency check of §5.2: durably, before taking the primary's records. Because a replica applies only committed records (it learns the commit index from the primary, bounded by what it has matched), its book never holds a record that is cut. The deposed primary's book may (it applied its own records at write time), which is why it restarts.
- **A replica that is behind the primary's oldest record** (the primary has checkpointed past it) receives the primary's journal file, from its checkpoint through a committed record, and its report store (whose older part nobody could make again without the dropped records), puts them in place of its own and restarts. Then it takes the records after them as any replica. Each node checkpoints on its own schedule; the book at a committed index is the same everywhere.
- A phase 1 pair still needs that copy by hand.
- The broken variant `add_only_resync` keeps the replica's own records and only appends what it lacks: TLC shows its journal no longer matches the primary's where it says it does (`ResyncedPrefix`).

---

## 6. Everything else that must survive a failover

### 6.1 What the journal already carries

| State | Where today | After a failover |
|---|---|---|
| Orders, their ages, every book | Journal records; checkpoints | Derived: the new primary has every committed record |
| Session and trading state, uncrosses | `TradingStateChange`, `Uncross` records | Derived |
| Trade ids, the sequence-id lease, reference and last-trade prices, dwell clock | `Counters` records | Derived |
| Engine kill switch, graduated kill switch | Engine `Counters` records | Derived |
| Risk positions, order-to-trade counters | `Position` records and replay of the trades | Derived |
| Expiry (GTD, DAY) | Each expiry cancel is journaled by the primary that decided it | Derived; the new primary's clock decides later ones |

### 6.2 Execution reports and the report store

The report store numbers each participant's reports 1, 2, ... in the order the order port released them. Reports of one participant can come from several workers (one per symbol), and their release order depends on thread timing, so a second node replaying the same journal would number them differently. Two ways to keep a client's resume point valid on a new primary:

- **Recommended: number reports in journal order.** Each event carries the index of the record that produced it and its ordinal within that record (one worker produces all of a record's events, in a deterministic order). The order port releases a pass's reports sorted by (index, ordinal), and numbers them so. Then every node derives the same streams from the committed journal; a replica maintains its own report store by applying committed records with reports on, and a client resumes after N on the new primary and gets N + 1. It also closes today's single-node gap that a report released but not yet stored when the process dies is lost, "because replay produces no reports" (Overview §3): a restart can regenerate the reports for records after the store's last one. **Built (lane reports, 2026-12-22)** for one node: updates with no record of their own get an `Outcome` record, and `include/ReportRebuild.h` does the regeneration. A replica started from a checkpoint numbers on from the primary's report store, which is copied with the journal (`include/QuorumCopy.h`).
- Alternative: replicate the report store as a second stream with its own commit point. Two logs, two fences, and the gap above stays.

### 6.3 Market data

The ITCH feed's sequence numbers come from a reservation file and its store is written without a sync (`include/ItchVenueFeed.h`, `include/MoldPacketJournal.h`); neither is replicated, and the new primary cannot know the last number the old one sent. Reusing a number is the one thing the feed must never do (a subscriber drops it as a duplicate, silently).

- **Recommended: a new MoldUDP64 session per term**, from sequence 1, the session name carrying the term; the snapshot service gives every subscriber the books on the new session. Subscribers see the session change and resynchronise, as T7's subscribers do after a matching engine failover. What a subscriber can miss: trade messages the old primary did not send before it failed, for trades that are committed; the trades are in every participant's report stream and in the books' state, not in the public tape. Decision for the author whether that is acceptable.
- Alternative: continue the session, with message numbers derived from the journal like the reports (§6.2). No resynchronisation for subscribers, at the cost of making the feed's numbering deterministic, and of the store being replicated or regenerated.
- The shared-memory feed `/orderbook_md` is local to a host by design; its readers move with the primary.

### 6.4 What is not in the journal

| State | Handling |
|---|---|
| Credentials, price bands, risk limits, the session schedule, rate limits (config files) | Identical files on every node. The replication handshake carries a hash of the effective configuration; a replica with a different one refuses to join, and a SIGHUP that changes it on the primary is refused while replicas are attached (phase 1) |
| Admin token, TLS keys and certificates | Per node, deployed with it |
| Order-port sessions and logins | Not carried: clients reconnect and log in to the new primary (§7) |
| Rate-limiter credit, throttle credit | Not carried, as across a restart today (Overview §10) |
| Report store, ITCH store and sequence file | Per node, derived (§6.2) or per term (§6.3) |
| Checkpoint files, `.torn` files | Per node |

---

## 7. Clients

- **Finding the new primary.** Recommended: one floating address (a VIP moved by `keepalived` or the operator) in front of the TLS sidecars; only the primary opens its order port, so a client's ordinary reconnect loop lands on the new primary with no change to existing clients. Alternative: a list of addresses tried in order (iLink's primary and backup), with a replica refusing the login with a new "not primary" error; that changes clients.
- **What they resend.** A request acked before the failover is committed and is never resent. A request sent but not acked may or may not be committed (it may be in the new primary's journal from the old term). The client logs in, resumes its report stream after the last number it processed, and reads the outcome: any report naming the order id means the order exists (accepted, filled, cancelled or rejected); no report by the end of the replay means it never committed, and the client resends it. Resending blindly is not safe: a duplicate id is refused only while the first order still rests in the book (`RejectReason::DuplicateOrderId`), not after it has filled.
- **What they may see twice.** Nothing, if they resume with the true last number they processed: reports are numbered per participant and the numbers are the same on every node (§6.2). A client that resumes from an earlier number sees those reports again, with the same numbers, and discards them. Market data: the new session starts at 1 (§6.3).
- **Drop copies** resume the same way.

---

## 8. Transport and authentication

- **Mutual TLS through a sidecar**, reusing PR #7's pattern: the replication listener binds loopback, stunnel in front of it terminates TLS 1.3 with the client-certificate lines enabled (`verifyChain`, a cluster CA), and each node's outbound connection goes through a client-mode stunnel (`deploy/tls/stunnel-client.conf` exists for tests). Each node's certificate names the node; the handshake checks the name against the configured peer list.
- **The handshake** carries a cluster id, the node id, the configuration hash (§6.4), the journal format version and the term; any mismatch refuses the connection, logged with both values.
- **Why authentication is a safety matter here, not only security:** a process that can speak the protocol can claim a high term (stopping the primary) or send a replica records under a forged term. mTLS limits that to cluster members; nothing defends against a cluster member that lies (§3).
- Alternative: native TLS in the engine; rejected for the same reason as for the order port (lane tls, Overview §9: OpenSSL inside the matching process).

---

## 9. Cost

**Model.** The primary sends a batch to the replicas as soon as it is written, in parallel with its own sync. With three nodes, one replica's acknowledgement completes the quorum:

    ack latency ≈ max( S_primary , RTT + S_replica,fastest ) + processing

where S is a write-and-sync and RTT a round trip to the replica. Under group commit this is paid once per batch, so throughput is bounded by batch size over that latency, not by one sync per order.

**Measured here, 2026-12-14** (`scripts/ha_cost_probe.py`; a 256-byte append then a sync, 1,000 times per run; a 256-byte TCP ping-pong with `TCP_NODELAY`, 20,000 times after 1,000 warm-up; Python's own overhead is in every figure, so they are upper bounds):

| What | Where | p50 | p99 |
|---|---|---:|---:|
| Write + `F_FULLFSYNC` (the journal's barrier on macOS) | Apple M3 Pro, internal SSD, APFS; two runs | 2.98 ms, 2.98 ms | 4.09 ms, 4.03 ms |
| Write + `fdatasync` | OrbStack Linux VM (kernel 7.2.12) on that Mac, overlay filesystem; two runs | 816 µs, 598 µs | 11.9 ms, 3.03 ms |
| TCP round trip | macOS loopback | 33.1 µs | 60.0 µs |
| TCP round trip | inside one Linux container | 2.9 µs | 3.8 µs |
| TCP round trip | container to container, bridge network on one VM | 4.5 µs, 4.5 µs | 22.6 µs, 20.7 µs |

None of these crosses a network card; the VM's disk is a file on the Mac's SSD. They say the probe works and that on this machine the sync dwarfs any local round trip, not what a server would do.

**From the repository.** On the hosted x86 VM of the one benchmark run (Overview §5): a durable ack (one fsync per order, Path D) at P50 95 µs, and the runner's probe of 1,000 synced 4 KiB writes in 0.21 s. PR #7 measured the report store's sync at 563 µs on a Linux VM and 2.8 ms on the M3.

**Not measurable here, so assumed** (each is an assumption, to be replaced by a measurement on the target hardware in phase 2):

| Quantity | Assumed | Basis |
|---|---|---|
| Same-rack round trip, kernel TCP, 10/25 GbE | 20–50 µs | Typical for kernel networking between two servers through one switch; kernel bypass would be lower |
| Cross-site round trip, 50 km of fibre | ≥ 0.5 ms | Light in fibre covers about 200 km per millisecond, so 100 km out and back takes 0.5 ms before any equipment |
| Server NVMe with power-loss protection, `fdatasync` | 10–50 µs | Such drives acknowledge a flush from protected cache; drive-dependent |

**What that gives** (ack latency per batch, before processing):

| Primary and replica disks | Link | Single node | Replicated (majority) | Added |
|---|---|---:|---:|---:|
| The hosted VM's (S ≈ 95 µs, Path D's durable ack) | same rack (30 µs) | 95 µs | max(95, 30 + 95) = 125 µs | ≈ 30 µs |
| Power-loss-protected NVMe (S ≈ 20 µs) | same rack (30 µs) | 20 µs | 50 µs | ≈ 30 µs: the network dominates |
| This Mac's (S ≈ 3 ms) | loopback | 3 ms | ≈ 3 ms | hidden in the sync |
| Any | cross-site (0.5 ms) | S | ≥ 0.5 ms + S | ≥ 0.5 ms |

So on one site, synchronous replication adds about one round trip per batch; across sites it adds the propagation delay, which is why this design keeps the quorum in one site and leaves cross-site disaster recovery (an asynchronous fourth node, with a stated RPO) to a later decision.

---

## 10. The model: `spec/ReplicatedJournal.tla`

**What it models.** Three nodes, each with a journal, its durable prefix, a durable term, and volatile state (role, how far its journal is known to match the primary's, its commit index, its book). Actions: a primary writes a record and applies it (journal first); a node syncs (group commit); a primary sends any record of its journal to a replica, which refuses a lower term (and the sender steps down) or checks the previous record, cuts a divergent suffix and appends; a replica acknowledges what is durable and matching; a primary commits the highest record of its own term durable on a quorum and releases everything up to it; a replica applies committed records; any node may be promoted at any moment by a quorum that durably moves to the new term; any node may crash, keeping only its durable journal and term. Who triggers a promotion is not modelled and not trusted.

**Properties** (all invariants):

| Property | Says |
|---|---|
| `OnePrimaryPerTerm` | No two nodes are primary in the same term |
| `OneAckerPerTerm` | At most one node releases anything in a term |
| `AckedOnQuorum` | Every acked record is durable, at its index, on a quorum |
| `AckedSurvives` | Every primary of the acking term or a later one holds every acked record |
| `DeposedCannotAck` | Nothing a primary writes after a newer term was elected is acked in its own term |
| `ResyncedPrefix` | The part of a replica's journal matched against the primary of its term is a prefix of that primary's journal |
| `BookMatchesLog`, `BooksAgree`, `BookIsCommitted` | No book holds a record its journal no longer has; replicas' books agree with each other and with everything acked |

**Non-vacuity, both kinds.** Six broken configs (one per audit finding, and one that commits an older term's record by counting replicas, the mistake Raft §5.4.2 describes) must fail on the matching property, and three witness configs must fail on an invariant that denies something the safety properties are about. `docs/Verification.md` has the bounds, state counts and the counterexamples.

**Abstractions, stated.** A vote is one atomic step (each voter's term rises strictly, so a voter cannot vote twice in a term unless the term regresses, which is the `volatile_term` variant). Message delivery is the sending step: a primary may resend any record of its own journal at any time, which covers a message delayed or repeated within its term, but a message delayed past its sender's change of term is not modelled. Such a message can only be taken by a node still in the sender's term, and there it does what it would have done on time: the record it carries is the only one of that term at that index, and the commit index it carries is an older, lower one. Records carry no content (the book is the sequence of records applied). Checkpoints, the report store, market data, membership change and liveness are not modelled. The bounds are small: three nodes, two terms with journals of two records, four terms with journals of one (the least that shows why a primary must not commit an older term's record by counting), and, by hand, three terms with two records.

---

## 11. Implementation plan

Each phase is one lane. Every phase keeps existing clients working unchanged and adds its flags through `setting()`/`flagOrEnv()`, `ConfigValidator`, `--help` and the Runbook.

### Phase 0: the journal becomes replicable (single node)

> **Built:** format v4 and the term store (`JournalFormatV4Test`, `JournalIndexAcrossCheckpointTest`, `TermStoreTest`), and reports numbered in journal order and made again after a crash (`ReportDeterminismTest`, `ReportRegenerationTest`; the store marks the index it holds reports through, rather than naming an index on each). The term store holds the term only; a vote is phase 2's to add. The term file is `<journal>.term`, with no flag.

- **Files:** `include/Journal.h` (format v4: term and log index per record inside the CRC; a checkpoint's covered index and term), `include/JournalBoot.h`, `src/MatchingEngine.cpp` (`checkpointInternal`, replay with events on), new `include/TermStore.h` (the durable term and vote, the sequence-file pattern), `src/TcpGateway.cpp` and `include/TcpGateway.h` (events carry their record's index and ordinal; reports released and numbered in journal order), `include/ReportStore.h` (each stored report names its record's index), `tools/` (journal tools read v4).
- **Tests:** `JournalFormatV4Test` (v3 reads as term 0; v4 refused by a v3 build), `JournalIndexAcrossCheckpointTest`, `TermStoreTest` (a crash between write and rename never regresses the term), `ReportDeterminismTest` (two engines, one live and one replaying its journal with events on, give byte-identical per-participant report streams and ITCH messages over a random flow on several symbols), `ReportRegenerationTest` (kill -9 between a record's sync and its report's store: the restart regenerates the report with its number).
- **What the operator gets:** a restart no longer loses a report released but not yet stored. Nothing else visible.

### Phase 1: a warm standby, operator failover, asynchronous (useful alone; RPO > 0)

> **Built, the standby** (lane standby, 2026-12-23): `include/Standby.h`, `src/Standby.cpp`, `MatchingEngine::beginReplay`/`applyRecord`/`finishReplay`, `JournalBoot.h` and `src/main.cpp`. A record is appended and synced, then applied through the call a restart replays with, then its reports are stored. A record the books refuse, or a report that is not the stored one, stops the standby for good. It takes its own checkpoints at the usual thresholds, so its journal is bounded; they move no index. `<journal>.standby` makes a start without `--standby-of` refuse until the promotion has made the new term durable. `StandbyBookEqualsPrimaryTest`, `StandbyPromoteTest`, `EngineStandbyTest`.

> **Built, the link** (lane link, 2026-12-23): `include/ReplicationLink.h`, `include/ReplicationWire.h`, `include/JournalTail.h`, `src/Replication.cpp`, `Journal::appendReplicated`. The primary listens and the standby connects. Terms must be equal, and the handshake also compares the content of the record at the standby's last index. `ReplicationShipTest`, `ReplicationHandshakeTest`, `StandbyRefusesLowerTermTest`, `JournalReplicatedAppendTest`, and the fuzz target `fuzz_replication_frames`.

- **What:** the primary ships records after they are durable locally (so the standby's journal is always a prefix of the primary's within a term) to one standby over mTLS; the standby writes, syncs, and applies them as it goes (hot) with events on, building its own report store. Promotion is an admin command on the standby: it writes term + 1 durably and refuses the old primary from then on. **An order acked but not yet shipped is lost at a failover, and the old primary must be killed (or its host powered off) before the promotion**, because two nodes cannot fence by quorum. The Runbook says so in its failover procedure.
- **Files:** new `include/ReplicationLink.h`, `src/Replication.cpp` (shipper thread reading the journal file; receiver), `src/main.cpp` (`--cluster-id`, `--node-id`, `--replicate-listen`, `--standby-of`), `include/ConfigValidator.h`, `src/AdminServer.cpp` (`/replication` status: lag in records and bytes; `POST /promote`), `deploy/tls/` (a replication sidecar config with mTLS on), `docs/Runbook.md`.
- **Tests:** `ReplicationShipTest`, `StandbyBookEqualsPrimaryTest` (at every checkpoint of a random flow), `StandbyRefusesLowerTermTest`, `StandbyPromoteTest`, `ReplicationHandshakeTest` (cluster id, config hash, format, term), `ReplicationSidecarMtlsTest` (a peer without a certificate gets nothing), `scripts/standby_failover.sh` (real binaries on fixed ports in 30300–30399: load, kill -9 the primary, promote, the books and every report stream match the standby's journal; the acks lost are exactly those beyond the shipped point).
- **What the operator gets:** recovery from a lost host in minutes, without restoring a journal from backup, with a measured and monitored loss window.

### Phase 2: the quorum protocol (the design of §5; RPO 0)

> **Built, the protocol** (lane protocol, 2026-12-23): `include/QuorumCore.h` is §5 one message at a time, with no socket or thread; `include/ReplicationQuorum.h` and `src/ReplicationQuorum.cpp` are a node's sockets and threads around it; `Journal::truncateTo`, the `TermStart` record and the vote in `<journal>.term` are its durable parts. Where it differs from §5, or §5 left it open:
> - A primary ships a record once it is durable on the primary, as phase 1 does, so the primary's sync and the replica's follow each other instead of overlapping (§9 assumed they could overlap).
> - Every node starts as a replica, the last primary and a new cluster's first one too: an operator promotes one.
> - A primary tells each peer that does not follow it its term, once a second. Without that a primary cut off and replaced would never learn of it: it and its successor dial nobody.
> - A replica tells the primary where its journal could agree (the last index not above the question's and of a term not above it), and the primary answers with its own such position, so a divergent suffix costs a question a term, not one a record.
> - The vote is modelled in steps, with a term heard without a vote, in `spec/ReplicatedJournalVote.tla`, which extends the model of §10.
>
> `QuorumModelTest` (three nodes, a network that loses, delays, repeats and reorders, crashes, and the model's properties after every step), `QuorumCommitTest` (sockets), `VoteDurabilityTest`, `ReplicaTruncatesDivergentSuffixTest`.

> **Built, the chaos suite and trace validation** (lane chaos, 2026-12-23): `scripts/chaos_ha.sh`, `tools/ChaosHarness.cpp`, `tools/chaos/`, `spec/TraceReplicatedJournal.tla` with `spec/replication_trace.py`. It differs from the text below in this: the nodes are processes on one host behind the proxy, not containers in `deploy/chaos-ha/`; nothing is reordered inside a TCP stream; clock jumps are not injected; five minutes run on every push and an hour every night. The traces are held to `ReplicatedJournalVote.tla`.

- **What:** acknowledgements from replicas, the commit index, release of acks, reports and market data at the commit index (the pipeline lane's durable point), the consistency check and durable suffix truncation, the vote, the term-start record, step-down and restart of a deposed primary, a journal-only witness mode.
- **Files:** `src/Replication.cpp`, `include/ReplicationLink.h`, `include/Journal.h` (`truncateTo(index)`, durable), `src/TcpGateway.cpp` (the release gate reads the commit index), `src/MatchingEngine.cpp` (a primary that steps down halts), `src/main.cpp` (`--peers`, `--journal-only`), `src/AdminServer.cpp` (`POST /promote` runs the vote).
- **Tests:** `QuorumAckTest` (an ack waits for one replica's sync; held with the fault-injection build's `journal.commit.*` points), `DeposedPrimaryCannotAckTest` (the old primary is held, a promotion happens, the old primary is released: none of its later requests is acked, its order port halts), `ReplicaTruncatesDivergentSuffixTest`, `VoteDurabilityTest`, `ReplicationNeverBlocksWorkerTest` (a replica that stops reading does not slow a worker's journal write; REPL-3), and **trace validation**: each node logs its protocol steps, and TLC checks every trace of the chaos suite is a behaviour of `ReplicatedJournal.tla` (as `TraceMatchingEngine.tla` does for the book).
- **The chaos and partition suite** (`deploy/chaos-ha/`, nightly in CI, needed from this phase on): three real `OrderEngine` nodes in containers, a fault proxy on every link that can drop, hold, delay and reorder per direction, and a client workload with unique order ids that records every ack and every report it receives. Faults: `kill -9` of any node at any point, `SIGSTOP` of the primary for longer than any timeout (the slow primary), symmetric and asymmetric partitions, a disk stall on one node (fault injection), promotion while the old primary is alive, a replica restarted with a divergent suffix, clock jumps (which must change nothing). The checker, after the run and a quiescent period: every acked order is in every node's committed journal; the journals are prefixes of one another; the books are identical; each participant's report stream is the same on every node, gap-free, and contains every report a client received; no ack came from a node after a newer term was elected unless the record is committed in the final journal; no report or market-data message describes a record that is not committed. It must also fail when run against the phase-1 build in a partition (an acked order lost), to show it can.
- **What the operator gets:** failover without losing an acked order, triggered by one command, safe even if the old primary is still running.

### Phase 3: clients and outputs across a failover

> **Built** (2026-12-23), decisions 7 and 8 of §13 as recommended there. A node that replicates publishes each term in a session named by it, with files of its own (`itchFeedOfTerm`, `include/ConfigValidator.h`; MatchingRules Rule 13.12). The Ack of a login carries the primary's term, which §7 lacked: "no report names it" says an order never committed only if the primary is a **later** one than it was sent to; on the same primary the order may still be on its way. `deploy/ha/keepalived.conf` moves the floating address to the node whose `/readyz` is 200. `FailoverClientsTest.cpp` holds the three tests below, `scripts/floating_address_test.py` runs the address on containers, and the chaos suite's clients resend by the rule while one subscriber follows every primary's feed.

- **What:** a new MoldUDP64 session per term with the snapshot service on the new primary; report streams resumed against any node; the order port opened only on the primary; the floating address and its runbook; drop copies.
- **Files:** `include/ItchVenueFeed.h` (session from the term), `src/main.cpp`, `src/TcpGateway.cpp`, `deploy/` (keepalived or the operator's script), `docs/Runbook.md`.
- **Tests:** `FailoverReportResumeTest` (a client resumes on the new primary with no gap and no repeat), `FailoverItchSessionTest` (subscribers see the new session and a snapshot; no number reused), `ClientResendAfterFailoverTest` (an unacked order is found committed or resent exactly once), chaos-suite clients doing all three.
- **What the operator gets:** a failover clients can follow without manual reconciliation.

### Phase 4: resync and membership

> **Built** (2026-12-23), for a quorum; a phase 1 pair is as it was. `include/QuorumCopy.h` (the files), `src/ReplicationQuorum.cpp` (the link), `src/QuorumCore.cpp` (the rules), `spec/ReplicatedJournalReplace.tla` (a lost disk). Where it differs from the text below, or adds to it:
>
> - **Files, then a restart.** A book cannot be exchanged under a running engine, so the replica writes the files beside its own, syncs and checks them, renames the store and then the journal, and ends with exit code 75, as a deposed primary does. Its supervisor starts it again. The term file stays: it says whom the node voted for. The files are sent whole each time, also after a connection that broke.
> - **Retention** is as in phase 2: a checkpoint waits for a connected replica until the journal has 256 MiB, and not for one that is away. After a copy the primary waits 30 s for the replica to come back, so that a small journal does not pass it again meanwhile.
> - **A dead node is replaced under its own id, on an empty disk, with no membership change.** The set of nodes stays the same, so no term has to carry it. The danger is what the lost disk had promised: records it acknowledged, votes it gave. A node that finds neither journal nor term file marks its disk (`<journal>.blank`) before it does anything else, and while the mark is there gives no vote, does not stand and acknowledges nothing until every other node has told it its term. Then it follows the primary, and once it has all that the primary had at that moment the mark goes. If no other node has a record either, none was lost, and the mark goes at once: that is how a new cluster starts.
> - **So a new cluster's first promotion needs all three nodes up**, and an empty node makes up no quorum until the other two have both answered it. One disk of three may be lost at a time.
> - Changing which nodes there are (another id, five instead of three) is still a restart of all of them with other `--peers`.
>
> `RejoinAfterCheckpointTest` holds all three tests below, on sockets; `QuorumCopyTest` the files (a full disk, a damaged journal, a primary that writes and checkpoints meanwhile); `scripts/quorum_rehearsal.py` and the chaos suite do it with real nodes, the suite losing a disk while the primary is down and holding every node's trace to the specification.


- **What:** a replica behind the primary's checkpoint gets the checkpoint file and the suffix; a deposed primary rejoins as a replica automatically; journal retention on the primary bounded by the slowest replica (with a cap after which that replica is resynced by snapshot); replacing a dead node (a membership change, itself a term change).
- **Tests:** `RejoinAfterCheckpointTest`, `DeposedPrimaryRejoinsTest`, `ReplaceNodeTest`; the chaos suite with long partitions.
- **What the operator gets:** no hand-copying of journals.

### Phase 5 (optional): automatic failover, cross-site

- **What:** a failure detector and pre-vote on the replicas, priorities (the witness never leads), or an etcd lease as the trigger; an asynchronous fourth node in a second site with a stated RPO.
- **Tests:** the chaos suite with no operator; a measurement of failover time.

---

## 12. Sources

- Deutsche Börse Group, *T7 Release 14.1 Incident Handling Guide*, version 5.9, March 2026 (eurex.com), §2, §3.4, §3.5, §3.8, §3.10, §3.11.
- CME Group Client Systems Wiki, iLink architecture and MSGW failover scenarios (cmegroupclientsite.atlassian.net), read in search excerpts only.
- M. Fowler, "The LMAX Architecture", 2011 (martinfowler.com/articles/lmax.html).
- eBay NuRaft README and docs (github.com/eBay/NuRaft): features, license, dependencies, election priority.
- Baidu braft README (github.com/baidu/braft).
- Real Logic Aeron Cluster wiki (github.com/real-logic/aeron/wiki).
- D. Ongaro and J. Ousterhout, "In Search of an Understandable Consensus Algorithm (Extended Version)", 2014: the log matching, election restriction and own-term commit rules used in §5.
- This repository: the commits named in §2, `include/Journal.h`, `include/ReportStore.h`, `include/ItchVenueFeed.h`, `include/MoldPacketJournal.h`, Project_Overview.md §3–§5.

## 13. Decisions for the author

1. Hand-written replication held to the spec, rather than NuRaft (§4.3). **Confirmed by the author, 2026-12-22.**
2. Three nodes with a journal-only witness as the third (§4.1). **Confirmed by the author, 2026-12-23.**
3. The operator triggers promotion, through a vote; automatic elections only in phase 5 (§4.2). **Confirmed by the author, 2026-12-23.**
4. An ack waits for a majority (one of two replicas); a primary without a quorum stops acking and never falls back to asynchronous on its own (§5.2). **Confirmed by the author, 2026-12-23.**
5. A deposed primary halts and restarts as a replica, rather than trying to roll its book back (§5.3). **Confirmed by the author, 2026-12-23.**
6. Reports numbered in journal order, derived on every node, rather than a replicated report store (§6.2). **Confirmed by the author, 2026-12-22.**
7. A new MoldUDP64 session per term, rather than continuing the old session's numbers; subscribers may miss the old primary's last trade messages (§6.3). **Confirmed by the author, 2026-12-24.**
8. One floating address rather than a client-side list, so existing clients need no change (§7). **Confirmed by the author, 2026-12-24.**
9. Phase 1 ships with a stated loss window (asynchronous) and a mandatory kill of the old primary; skip it and go to phase 2 if no loss window is acceptable even temporarily (§11).
10. Cross-site disaster recovery is not in this design's quorum (§9).
11. A new cluster's first promotion waits for all three nodes, so that an empty disk is told from a lost one without a flag that somebody could set wrongly (§11, phase 4). The alternative is a flag for the first start. **Confirmed by the author, 2026-12-24.**
12. A replica that a checkpoint has passed takes the primary's files by itself and restarts, rather than waiting for an operator (§5.5). The files are sent whole each time, also after a broken connection, rather than from where it broke. **Confirmed by the author, 2026-12-24.**
