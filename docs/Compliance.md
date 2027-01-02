# Compliance Feature Matrix

> This document maps engine features to regulatory requirements. It is
> intended for auditors and regulators.
>
> **Status means what the shipped binary does** (`OrderEngine`, `src/main.cpp`,
> the only one). A row that says a feature runs cites, in its **Wiring · test**
> column, the code that turns it on and the ctest that checks it. "Library only,
> not enabled" means the code exists and is unit-tested, but `OrderEngine` does
> not switch it on and no
> configuration key can; those rows have no wiring to cite. Most rows were
> once marked Implemented on the strength of library code alone.

## Regulatory Coverage

### MiFID II — RTS 6 (Algorithmic Trading)

| Requirement | Article | Implementation | File | Wiring · test | Status |
|------------|---------|---------------|------|---------------|--------|
| Kill switch | Art. 4(1) | `GraduatedKillSwitch` with 4 escalation levels: Throttle (10% rate), SymbolHalt, GlobalHalt, Kill. The engine consults it on every new order and every replace that grows or reprices, on both engine paths; a SymbolHalt or GlobalHalt also halts the books (a journaled state change) until `unhaltSymbol`/`reset` resumes the ones it halted, and a participant throttled to 0 is refused outright (`RiskLedgerTest`). In `OrderEngine` an operator halts and resumes a symbol or every book, and blocks and unblocks a participant (throttle 0, and its resting orders cancelled), with `POST /controls`; each is journaled and a restart keeps it. No control sets a partial throttle or the Kill level. The order port also takes a per-participant kill message: a one-shot cancel of that participant's resting orders, each cancel journaled. It is not sticky: the participant can send new orders straight away. | [GraduatedKillSwitch.h](../include/GraduatedKillSwitch.h), [AdminControls.cpp](../src/AdminControls.cpp), [TcpGateway.cpp](../src/TcpGateway.cpp) | Kill message: `OrderRequest::Type::KillSwitch` in `src/TcpGateway.cpp` (`engine_.submitKill`) · `KillJournalTest`, `GatewayLoginTest` (KillSwitchRequiresMatchingCredential). <!-- claim:kill-participant --> Halts and blocks: `src/AdminControls.cpp` · `AdminControlsTest` | ⚠️ No partial throttle or Kill level |
| Self-trade prevention | Art. 5(1) | `SelfTradeProtection` with 4 modes: CancelResting, CancelIncoming, CancelBoth, DecreaseAndCancel. `OrderEngine` runs the default, which cancels the incoming order, for every participant; the other modes need `setSTPMode()`, which it does not call. | [SelfTradeProtection.h](../include/SelfTradeProtection.h) | Default: `getSTPMode` in `include/OrderBook.h`, applied in the match loop of `src/OrderBook.cpp` · `StpSemanticsTest` (StpSemantics.ModeNoneSelfCrossReportsCancelledBySTPNotFilled); `NoSelfTrade` in `spec/MatchingEngine.tla` (tla.yml) <!-- claim:stp-default-cancel-incoming --> | ⚠️ Default mode only |
| Throttling mechanisms | Art. 4(2) | Per-participant token bucket (`RateLimiter`), off by default. OrderEngine turns it on at startup, and again on a SIGHUP reload, when its `--config` file sets `rate_limit.default_rate` and `rate_limit.default_burst` (both > 0; one without the other refuses to boot). Kill-switch Level 1 throttle admits its fraction of a throttled participant's orders, but `OrderEngine` sets only the fraction 0, an operator's block. | [RateLimiter.h](../include/RateLimiter.h) | `applyRateLimit` in `src/main.cpp` (startup and SIGHUP → `reconfigure`) · `EngineRateLimitConfigTest` (the real binary, at startup), checked per order in `src/MatchingEngine.cpp` (`rateLimiter_.allow`) · `RateLimiterReconfigureTest` <!-- claim:rate-limit-reload -->; the real binary's reload is exercised by Runbook §6 under `scripts/runbook_smoke.sh` (CI job `runbook-smoke`, not ctest) | ⚠️ Off by default |
| Order-to-trade ratio monitoring | Art. 7 | OTR tracked per participant via `ParticipantStats`. `/otr?participantId=X` on OrderEngine's admin port reports symbol 0 only. | [OrderBook.h](../include/OrderBook.h), [AdminServer.cpp](../src/AdminServer.cpp) | `AdminServer::generateOtrResponse` in `src/AdminServer.cpp` · `AdminReadHandoverTest` (requests `/otr`) · counting: `CriticalFixesTest` (AuditFixes.CancelDoesNotInflateOrderToTradeRatio). <!-- claim:otr --> | ⚠️ Partial, symbol 0 only |
| Market making obligations | Art. 8 | `MatchAlgorithm::ProRata` matching for designated contracts. `ParticipantRole` enum (`Regular`/`LMM`/`DMM`) with 40% floor allocation guarantee and rounding-remainder priority for market makers. <!-- claim:prorata-lmm-floor --> `OrderEngine` creates every symbol as PriceTime and assigns no roles. | [OrderBook.h](../include/OrderBook.h) | — | ⚠️ Library only, not enabled |

### MiFID II — RTS 7 (Direct Electronic Access)

| Requirement | Article | Implementation | File | Wiring · test | Status |
|------------|---------|---------------|------|---------------|--------|
| Pre-trade risk limits | Art. 2 | Per-participant `RiskLimits` (max order size, max notional, max position). Checked before order acceptance. `OrderEngine` requires a position limit (`participant.<id>.position_limit`) for every participant its credentials name, unless `--no-risk-limits`, and applies it across all symbols. It never calls `setRiskLimits()`, so order size and notional are unlimited, and no config key sets them. | [OrderBook.h](../include/OrderBook.h), [ParticipantRiskState.h](../include/ParticipantRiskState.h) | `setPositionLimit` in `src/main.cpp` · `EngineRequiresControlsTest` | ⚠️ Position limit only |
| Message throttling | Art. 3 | `RateLimiter` with per-participant and default rates. Off by default (see Art. 4(2) above). | [RateLimiter.h](../include/RateLimiter.h) | As Art. 4(2) | ⚠️ Off by default |

### SEC Regulation SCI

| Requirement | Rule | Implementation | File | Wiring · test | Status |
|------------|------|---------------|------|---------------|--------|
| Capacity planning | 1001(a) | Capacity monitoring (queue depth 90%, memory 95%, disk 90%) at the compiled-in thresholds. Only the queue-depth and journal-disk checks have a data source, so the memory check never fires. In `OrderEngine` the disk check is `DiskWatch`'s, on every node role. Webhook alerting when `alert_webhook_url` is set. | [CapacityMonitor.h](../include/CapacityMonitor.h), [docs/CapacityPlanning.md](CapacityPlanning.md) | `MatchingEngine::startAsync`; data sources in `installCapacityCallbacks`; alerts by `setAlertDispatcher` in `src/main.cpp` · `CapacityMonitorIntegrationTest` <!-- claim:capacity-monitor --> | ⚠️ Partial |
| Business continuity | 1001(b)(1) | A node recovers by replaying its journal. A warm standby can be promoted by an operator after the primary dies; it follows asynchronously, so orders acknowledged and not yet shipped are lost, and nothing prevents two primaries but the operator (Runbook §10). Three nodes with `--peers` acknowledge an order once two disks have it, and a promotion there takes the old primary's quorum away. The earlier role flag, `--role` / `OB_NODE_ROLE`, refuses to boot. | [JournalBoot.h](../include/JournalBoot.h) | `EngineRefusesReplicationRoleTest` <!-- claim:repl-refuses-role --> | ⚠️ Partial: manual failover; a pair has a loss window |
| Incident reporting | 1002(b) | `IncidentLogger` writes NDJSON incident records with ns-precision timestamps, symbol, trigger condition, book state summary. Hourly rotation. Nothing in `OrderEngine` opens one (the engine's unused `enableIncidentLog()` hook was removed). | [IncidentLogger.h](../include/IncidentLogger.h) | — | ⚠️ Library only, not enabled |
| System intrusion | 1001(a)(2) | N/A — network security is deployment-specific (firewall, TLS termination via sidecar). | — | — | ⚠️ Deploy-time |

### SEC Rule 15c3-5 (Market Access Rule)

| Requirement | Section | Implementation | File | Wiring · test | Status |
|------------|---------|---------------|------|---------------|--------|
| Financial risk management | (c)(1)(i) | Pre-trade risk limits with max order size, max notional, position limits. `OrderEngine` sets the position limit only (see RTS 7 Art. 2). | [ParticipantRiskState.h](../include/ParticipantRiskState.h) | As RTS 7 Art. 2 | ⚠️ Position limit only |
| Erroneous order prevention | (c)(1)(ii) | Circuit breaker (fixed 5%, see below) and, in OrderEngine started with a config file, each symbol's static price range: `instrument.<s>.min_price` / `max_price` are required for every symbol, and an order or replace priced outside them is rejected with `OutOfPriceRange` before the ack. Without a config file, a book centres its range on its first resting order, so that order picks it. The percentage price band defaults to off and nothing sets it. | [OrderBook.h](../include/OrderBook.h) | Breaker: as Circuit breakers below. Range: `src/main.cpp` (`setPriceRange` per symbol, before replay) · `PriceRangeTest`, `EngineRequiresPriceBandTest` (real OrderEngine) <!-- claim:price-range --> | ⚠️ Breaker; price range only with a config file |
| Kill switch | (c)(2) | `GraduatedKillSwitch` with process-level termination. Consulted on admission and replace, and its halts halt the books (see RTS 6 Art. 4(1)); in `OrderEngine` an operator engages the halts and blocks with `POST /controls`; nothing engages the Kill level or sets its checkpoint and shutdown functions. | [GraduatedKillSwitch.h](../include/GraduatedKillSwitch.h) | `src/AdminControls.cpp` · `AdminControlsTest` | ⚠️ Halts and blocks; no process-level kill |

### Volatility Controls

| Feature | Standard | Implementation | File | Wiring · test | Status |
|---------|----------|---------------|------|---------------|--------|
| LULD-style pauses | NMS Plan | None. No Limit State and no pause: the nearest controls are the circuit breaker and price bands below ([MatchingRules.md](MatchingRules.md) Rule 7.5). | — | — | ❌ Not implemented |
| Circuit breakers | Exchange rules | Per-symbol circuit breaker at 5% of the reference price, tested against the price of every continuous print — an arriving order's, a replace's, an elected stop's — before it prints; the reference is set by the first print, never by an order. `setCircuitBreakerThreshold()` has no caller in `OrderEngine`, so it is fixed. A trip moves the symbol into `TradingState::VolatilityAuction` before the out-of-band print; the auction reopens with a cross after the dwell (`volatility_auction_dwell_ms`, default 5 minutes), driven by the expiry tick ([MatchingRules.md](MatchingRules.md) Rule 7.4). | [OrderBook.h](../include/OrderBook.h) | Default in every book; `printBand` in `src/OrderBook.cpp`, reopen in `MatchingEngine::expireOrders` · `VolatilityBreakerTest` <!-- claim:circuit-breaker --> | ✅ Enabled |
| Market-order collar | Exchange rules | A market order, or an elected stop, trades at most 5% from the opposite touch it arrives at; the remainder is cancelled. Default in every book, under both matching algorithms ([MatchingRules.md](MatchingRules.md) Rule 9.5). | [OrderBook.h](../include/OrderBook.h) | Default in every book · `MarketCollarTest` <!-- claim:market-collar --> | ✅ Enabled |
| Price bands | Exchange rules | `priceBandPct_` admission filter rejects individual orders outside [ref±X%]. Defaults to 0 (off); `setPriceBandPct()` has no caller and no configuration key. | [OrderBook.h](../include/OrderBook.h) | — | ⚠️ Library only, not enabled |

### On-Close Order Types

| Feature | Standard | Implementation | File | Wiring · test | Status |
|---------|----------|---------------|------|---------------|--------|
| Market-on-Close (MOC) | Exchange rules | MOC orders park in `onCloseOrders_` during Continuous/PreOpen/AuctionOpen; released to auction market orders at `AuctionClose`; fill at the uncross clearing price. Only OrderEngine started with `--session-schedule` moves books to `AuctionClose`. Without it, MOC and LOC orders are refused (`OrderTypeNotAllowedInState`). | [OrderBook.h](../include/OrderBook.h), [SessionScheduler.cpp](../src/SessionScheduler.cpp) | `--session-schedule` in `src/main.cpp` → `SessionPhase::CloseAuction` in `src/SessionScheduler.cpp` · `MocLocTest` (MOC_ReleasedOnAuctionCloseTransition, MOC_FillsAtUncrossPrice), `SessionSchedulerTest`, `OnCloseSessionEndTest` <!-- claim:moc-loc --> | ⚠️ Off by default (`--session-schedule`) |
| Limit-on-Close (LOC) | Exchange rules | LOC orders park until `AuctionClose`; admitted to the limit book; the unfilled remainder is cancelled via `cancelLocOrders()` after the uncross. Same wiring as MOC. | [OrderBook.h](../include/OrderBook.h) | As MOC · `MocLocTest` (LOC_ParticipatesInCloseAtLimitPrice, LOC_OutsideClearingPrice_CancelledAfterUncross) <!-- claim:moc-loc --> | ⚠️ Off by default (`--session-schedule`) |

### Market Integrity

| Feature | Regulation | Implementation | File | Wiring · test | Status |
|---------|-----------|---------------|------|---------------|--------|
| Wash trade detection | Dodd-Frank § 747 | None. Nothing detects or flags a trade between participants with a common beneficial owner. Self-trade prevention (RTS 6 Art. 5(1) above) acts only on two orders from the same participant id. | — | — | ❌ Not implemented |
| Audit trail | SEC 17a-25 | Journal (with `--journal`) with `steady_clock` timestamps — monotonic, not wall-clock time — replayed on boot. Not a full trail: a checkpoint **replaces** the journal with a snapshot of resting orders, discarding every fill and cancel before it, and one runs automatically at 250,000 entries / 64 MiB and on every clean OrderEngine shutdown. | [Journal.h](../include/Journal.h), [JournalBoot.h](../include/JournalBoot.h) | `bootJournal` in `src/main.cpp` · `EngineReplaysJournalTest`, `GatewayJournalRestartTest` (real OrderEngine) <!-- claim:journal-replay-on-boot --> | ⚠️ Not a retained trail |
| Market data integrity | Reg NMS | Shared-memory market data feed with sequence numbers, gap detection, versioned schema. Published by `OrderEngine` from the order port's thread, its one writer. A book's snapshot is published only after the order port dropped an update for it, so a subscriber that falls behind has none on demand to resync from. | [MarketDataPublisher.h](../include/MarketDataPublisher.h) | `mdPub.createListener` per book in `src/main.cpp` · `GatewayMarketDataThreadTest`, `MarketDataGapTest`, `MarketDataSchemaTest` <!-- claim:md-shm-gap-reset --> | ✅ Enabled |
| Maker-Taker Fee Calculation | Dodd-Frank / exchange rules | `FeeEngine` calculates maker-taker rebates on every fill event — once a fee schedule is set. `OrderEngine` sets none, so it never runs. | [FeeEngine.h](../include/FeeEngine.h) | — | ⚠️ Library only, not enabled |

## Observability Infrastructure

All endpoints are on OrderEngine's admin port (`src/AdminServer.cpp`).

| Feature | Implementation | Endpoint | Wiring · test |
|---------|---------------|----------|---------------|
| Prometheus metrics | `MetricsRegistry` with counter/gauge/histogram export | `GET /prometheus` | `generatePrometheusResponse` · `AdminServerEndpointsTest` |
| Health check | Liveness probe | `GET /health` | `generateHealthResponse` · `AdminServerEndpointsTest` |
| Order book snapshot | L2 depth (10 levels) | `GET /book?symbolId=X` | `generateBookResponse` · `EngineReplaysJournalTest` (reads `/book` from the real binary) |
| OTR monitoring | Per-participant stats, symbol 0 only | `GET /otr?participantId=X` | `generateOtrResponse` · `AdminReadHandoverTest` |
| Structured logging | `QueuedLogSink` when `log_sink = stderr`, which drops and counts lines when stderr is not read; `NullSink` otherwise | N/A (stderr) | `src/main.cpp` · `StructuredLogTest` · `EngineStuckLogTest` |
| Webhook alerts | `AlertDispatcher` with Slack, PagerDuty, Generic formats; `http://` only | N/A (push) | `alert_webhook_url` in `src/main.cpp` · `AlertDispatcherTest` |

## Formal Verification

10 TLA+ specifications model parts of the engine at small bounds. None is linked to the C++ by a refinement proof. Five model code `OrderEngine` runs; `Oco.tla` models library code it never calls, and `Risk.tla` the position ledger it runs under tiers it does not set; `ReplicatedJournal.tla`, `ReplicatedJournalVote.tla` and `ReplicatedJournalReplace.tla` model the quorum that runs with `--peers` ([HighAvailability.md](HighAvailability.md)), and the traces of the chaos runs are checked against them. See [Verification.md](Verification.md) ("Scope") for what each checks and covers.

| Component | Spec File | Invariants Verified |
|-----------|-----------|-------------------|
| MPSC Queue | `spec/MpscQueue.tla` | No item invented or duplicated, per-producer FIFO, every item eventually consumed (not linearizability) <!-- claim:tla-concurrency-specs --> |
| Engine Consumer Loop | `spec/EngineConsumer.tla` | No item invented or duplicated, every item eventually consumed, no lost wake-up <!-- claim:tla-concurrency-specs --> |
| Snapshot Consistency | `spec/SnapshotLocked.tla` | No torn reads: with `bookLock_` held, a snapshot is one point in time; without the lock (`SnapshotLockedBroken.cfg`) TLC finds a torn one <!-- claim:tla-concurrency-specs --> |
| Matching Engine | `spec/MatchingEngine.tla` | Price priority, time priority, execution at the passive price, no crossed book, no self-trade (default STP), no empty resting order, FIFO queues, quantity conservation — Limit orders, modify and replace, at `MatchingEngine.cfg` bounds; each property but conservation and non-negativity has a broken cfg that CI requires to fail <!-- claim:tla-matching-engine --> |
| Auction Protocol | `spec/Auction.tla` | Session transitions only through the enforced table, no trade outside Continuous but the uncross, one clearing price per uncross, a volatility auction always reopens <!-- claim:tla-auction --> |
| OCO Atomicity | `spec/Oco.tla` | No double-fill on OCO pairs. Library only: `OrderEngine` never registers an OCO pair <!-- claim:tla-small-specs --> |
| Risk Hierarchy | `spec/Risk.tla` | Limit enforcement, two tiers (Firm over Traders). `OrderEngine` runs the position ledger; the tiers are library only <!-- claim:tla-small-specs --> |

## Audit Contact

For questions about this compliance matrix, contact the engineering team.
Document last updated: 2027-01-02.
