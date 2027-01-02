#pragma once

#include "OrderBook.h"
#include "DurabilityGate.h"
#include "Journal.h"
#include "ContingencyManager.h"
#include "FeeEngine.h"
#include "CatReporter.h"
#include "HierarchicalRiskManager.h"
#include "MpscQueue.h"
#include "RingBuffer.h"
#include "FlatHashMap.h"
#include "LatencyTracker.h"
#include "RateLimiter.h"
#include "GraduatedKillSwitch.h"
#include "CapacityMonitor.h"
#include "Utils.h"
#include "BatchRiskValidator.h"
#include "ReplicationQuorum.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace OrderMatcher {

// Message struct for async ring buffer processing
#pragma pack(push, 1)
struct OrderRequest {
    enum class Type : uint8_t {
        NewOrder = 1,
        Cancel = 2,
        Modify = 3,
        CancelReplace = 4,
        KillSwitch = 5,
        Shutdown = 6,
        ExpireCheck = 7,
        // Session control (roadmap 1.8-H1 / G1): applied and journaled by the
        // book's owning worker, in order with that book's order flow.
        // TradingState carries the target state in newQty and, for PreOpen,
        // the trading date in expiryTime (0 = undated; decision 7).
        TradingState = 8,
        Uncross = 9,
        // Session end (cancelDayOrders): cancel symbolId's DAY orders, on the
        // book's owning worker like every other change the engine makes to it.
        DaySweep = 10
    };

    Type type;
    SymbolId symbolId;
    OrderId orderId;
    ParticipantId participantId;
    Side side;
    Price price;
    Quantity qty;
    OrderType orderType;
    Price stopPrice;
    Quantity displayQty;
    TimeInForce tif;
    uint64_t expiryTime;
    Price stopLimitPrice;
    PegType pegType;
    Price pegOffset;
    Price trailAmount;
    Quantity minQty;
    bool hidden;

    // For modify/cancel-replace
    Price newPrice;
    Quantity newQty;

    // End-to-end latency measurement ONLY. Stamped at enqueue with a cheap
    // monotonic counter (Utils::latencyClockTicks() — raw TSC on x86, portable
    // steady_clock ns elsewhere); the worker converts the delta to ns via
    // Utils::latencyTicksToNs() when recording the latency histogram. Purely
    // local to this host — NOT a wall-clock value and NOT forwarded over the
    // wire (the gateway re-stamps server-side; the wire OrderRequestV1/V2
    // .ingressNs field is decoded but not used for this measurement). Same
    // uint64_t size/offset as before, so the memcpy-compatible wire layout is
    // unchanged. 0 = unset.
    uint64_t ingressTsc = 0;
};
#pragma pack(pop)

// WHAT "ACCEPTED" MEANS, AND WHERE IT DOES NOT MEAN DURABLE
//
// Accepted means different things on the two paths, and the difference is a
// client-visible guarantee rather than an implementation detail:
//
//   SYNC  (start())      — the order has been matched. If durable client acks
//                          are enabled (enableDurableClientAcks), the fills it
//                          produced are additionally withheld until the journal
//                          entry behind them is fsync-durable, so acting on
//                          them is safe across a kill -9.
//
//   ASYNC (startAsync()) — the order has been QUEUED. Nothing has matched yet,
//                          nothing has been journalled, and nothing is durable.
//                          submitOrder returns at enqueue.
//
// So on the async path this type is an admission receipt, not a promise about
// the order's fate. A client that treats it as one can act on an order a crash
// erases. enableDurableClientAcks() REFUSES in async mode for exactly this
// reason — rather than gating the fills while leaving this ack as undurable as
// it was, which would advertise a guarantee that is not there.
//
// Closing that needs one DurabilityGate per concurrently-processing thread
// (its capture model holds a single in-flight order, so N workers corrupt each
// other's groups — a lock serialises that rather than preventing it) plus a
// drain that runs when the engine is idle, because durability becomes true at
// moments when no order is being processed: an explicit flush(), a later order
// filling the batch, a checkpoint.
//
// Until then the honest statement is the one above: async Accepted == queued.
// Venues that need a durable ack should run the sync path and accept its P50.
struct SubmitResult {
    enum class Status : uint8_t {
        // Sync: matched. Async: QUEUED — see the note above. Not "durable" on
        // either path unless durable client acks are enabled (sync only).
        Accepted,
        Rejected
    };

    Status status{Status::Rejected};
    RejectReason rejectReason{RejectReason::None};
    uint64_t sequenceId{0};

    static SubmitResult accepted(uint64_t sequenceId) {
        return {Status::Accepted, RejectReason::None, sequenceId};
    }

    static SubmitResult rejected(RejectReason reason) {
        return {Status::Rejected, reason, 0};
    }

    bool isAccepted() const { return status == Status::Accepted; }
};

class MatchingEngine {
    // tests/DaySweepWorkerTest.cpp runs the DAY sweep alone, with no session
    // transition and drain ahead of it, to place it inside a step end.
    friend struct MatchingEngineTestAccess;
public:
    using ClockFn = std::function<uint64_t()>;

    MatchingEngine();
    ~MatchingEngine();

    // Synchronous mode (direct calls, no threading)
    void start();
    void stop();

    // Async mode: spawns a pool of worker threads. Orders are routed by hashing the SymbolId.
    // Worker i pins itself to the i-th CPU the process may run on, or to
    // setWorkerCores()[i]; startAsync throws std::invalid_argument, starting
    // nothing, when that list fails Utils::workerCoresError.
    void startAsync(size_t numThreads = 1, size_t queueSize = 8192);
    void stopAsync();

    // The CPU each async worker pins itself to, in worker order (the
    // worker_cores key). Empty, the default, means the i-th allowed CPU. Set
    // before startAsync().
    void setWorkerCores(std::vector<int> cores) { workerCores_ = std::move(cores); }

    // How long stopAsync() waits for the workers before it starts reporting
    // which ones have not exited, and how often it repeats. It never gives up
    // and never detaches: a wedged worker still holds engine state, so
    // abandoning it would trade a visible hang for a use-after-free. The point
    // is that the hang stops being silent.
    void setShutdownReportInterval(std::chrono::milliseconds every) {
        shutdownReportInterval_ = every;
    }

    // Wait until all queued requests have been processed. It blocks the
    // caller's thread for every worker's queue, so no hot path calls it. The
    // callers (lane pipeline, 2026-12): the kill switches (sweepAndVerify,
    // on the caller's thread: the order port's runs on its event thread); the
    // session batches (setTradingStateBatch and the uncross and volatility
    // resumes, on the scheduler thread); checkpoints and gracefulShutdown;
    // TcpGateway::stop(), and an async TcpGateway without execution reports
    // after each request; PaperTrader. The order port with reports answers
    // at its worker's synced step end instead (D7).
    void waitForDrain();

    bool isAsync() const { return async_; }

    // ─── P3-6 Graceful shutdown with state persistence ───────────────────────
    // Summary of what a graceful shutdown did, returned so the caller can log /
    // assert the outcome. All counts are post-drain, point-in-time.
    struct ShutdownReport {
        size_t dayOrdersCancelled = 0;    // DAY orders cancelled at session end
        size_t gtdOrdersPersisted = 0;    // GTD survivors written to the checkpoint
        size_t otherOrdersPersisted = 0;  // GTC / other survivors written
        size_t ordersPersisted = 0;       // gtd + other (total snapshotted)
        bool   journalEnabled = false;    // false ⇒ nothing durable to restore from
    };

    // Deterministic, fail-safe shutdown. Order of operations (see the .cpp for
    // the rationale of each step):
    //   1. Stop admitting NEW orders (shuttingDown_ flag). In-flight requests
    //      already enqueued still drain — nothing already accepted is dropped.
    //   2. Drain the worker queues so every in-flight order finishes matching:
    //        · an in-flight IOC cancels its unmatched remainder during the match;
    //        · an in-flight partial fill completes (the batched match loop runs
    //          to completion) and the resting remainder is materialised before
    //          the snapshot, so it is persisted — never left half-processed.
    //   3. ONLY if cancelDayOrders: cancel every DAY order — journaled + logged
    //      — so a restart does not restore them.
    //   4. Checkpoint the remaining resting orders so a restart's
    //      replayJournal() restores them byte-for-byte.
    //
    // cancelDayOrders defaults to FALSE because a process stop is not the end
    // of a session. This used to cancel DAY orders unconditionally, and it is
    // what OrderEngine calls on SIGTERM — so every deploy, config reload or
    // crash-restart cancelled every client's DAY orders mid-session. Pass true
    // only from something that knows the session has actually ended. No such
    // caller exists yet: neither binary runs a session calendar, so a DAY order
    // expires only if it carries an expiryTime (both binaries run the expiry
    // sweep); one without behaves like GTC.
    //
    // Never throws, never crashes; safe to call once at process shutdown. The
    // engine is NOT torn down here — the caller still calls stop()/stopAsync().
    ShutdownReport gracefulShutdown(bool cancelDayOrders = false);
    bool isShuttingDown() const { return shuttingDown_.load(std::memory_order_acquire); }

    // Automated expiry timer (Gap 3): a sweep each interval, but in async mode
    // at most one queued per worker, so one that lags is swept less often.
    void startExpiryTimer(uint64_t intervalMs = 1000);
    void stopExpiryTimer();
    void setExpiryClock(ClockFn clock) { expiryClock_ = std::move(clock); }
    void clearExpiryClock() { expiryClock_ = {}; }
    uint64_t expiryNow() const;
    void expireOrdersFromClock();

    // Symbol management
    void addSymbol(SymbolId symbolId, MatchAlgorithm algo = MatchAlgorithm::PriceTime);
    OrderBook* getOrderBook(SymbolId symbolId);
    const OrderBook* getOrderBook(SymbolId symbolId) const;

    // Multi-symbol gateway.
    //
    // Two flavors with the same effect on the engine. New code should
    // prefer `submitOrder` — it returns a `SubmitResult` with the
    // reject reason on failure. `processOrder` is the legacy
    // fire-and-forget form; it discards the SubmitResult and is kept
    // only for backwards compatibility with tests and tools that don't
    // care about the rejection path.
    //
    // Sync mode (start()): the order is dispatched directly on the
    // caller's thread.
    // Async mode (startAsync()): the order is enqueued onto the
    // worker's MpscQueue and processed off-thread.
    void processOrder(SymbolId symbolId, OrderId orderId, ParticipantId participantId,
                      Side side, Price price, Quantity qty, OrderType type,
                      Price stopPrice = 0, Quantity displayQty = 0,
                      TimeInForce tif = TimeInForce::GTC, uint64_t expiryTime = 0,
                      Price stopLimitPrice = 0,
                      PegType pegType = PegType::None, Price pegOffset = 0,
                      Price trailAmount = 0, Quantity minQty = 0, bool hidden = false);
    SubmitResult submitOrder(SymbolId symbolId, OrderId orderId, ParticipantId participantId,
                             Side side, Price price, Quantity qty, OrderType type,
                             Price stopPrice = 0, Quantity displayQty = 0,
                             TimeInForce tif = TimeInForce::GTC, uint64_t expiryTime = 0,
                             Price stopLimitPrice = 0,
                             PegType pegType = PegType::None, Price pegOffset = 0,
                             Price trailAmount = 0, Quantity minQty = 0, bool hidden = false);

    // `requester` is the participant asking, and an order it does not own is
    // left alone (RejectReason::NotOrderOwner). Cancel/Modify/CancelReplace
    // address an order by id, and the id says nothing about who may touch it —
    // so without this, any session that could guess an id could cancel another
    // firm's resting order. kAnyParticipant is the default and means "no
    // check", which is what internal and simulation callers want.
    void cancelOrder(SymbolId symbolId, OrderId orderId,
                     ParticipantId requester = kAnyParticipant);
    bool modifyOrder(SymbolId symbolId, OrderId orderId, Quantity newQty,
                     ParticipantId requester = kAnyParticipant);
    bool cancelReplace(SymbolId symbolId, OrderId orderId, Price newPrice, Quantity newQty,
                       ParticipantId requester = kAnyParticipant);
    SubmitResult submitCancel(SymbolId symbolId, OrderId orderId,
                              ParticipantId requester = kAnyParticipant);
    SubmitResult submitModify(SymbolId symbolId, OrderId orderId, Quantity newQty,
                              ParticipantId requester = kAnyParticipant);
    SubmitResult submitCancelReplace(SymbolId symbolId, OrderId orderId,
                                     Price newPrice, Quantity newQty,
                                     ParticipantId requester = kAnyParticipant);

    // Kill switch: cancel all orders for a participant across ALL symbols
    uint64_t killSwitch(ParticipantId participantId);
    // Async only, and without waiting: queue that sweep on every worker, behind
    // everything queued before it, with ends[w] its position + 1 in worker w's
    // ring (see lastQueuedEnd). Refused if a worker had no room for it, or the
    // engine is stopping; the workers that took it sweep their books all the same.
    SubmitResult submitKill(ParticipantId participantId, std::vector<uint64_t>& ends);

    // Risk management
    void setRiskLimits(SymbolId symbolId, ParticipantId participantId, const RiskLimits& limits);

    // Set the market-maker role for a participant across all symbols.
    // Role determines guaranteed fill allocation in pro-rata matching.
    void setParticipantRole(ParticipantId p, ParticipantRole role);

    // ─── Contingent orders (OCO) ─────────────────────────────────────
    // Link two same-symbol orders One-Cancels-Other: the first to execute
    // (any fill) cancels the other. The cancel runs synchronously right
    // after the triggering order is processed — thread-per-symbol makes
    // that race-free — and is journaled so replay reproduces it.
    // A link names the order with that id on that symbol (MIDS-2), and ends
    // when the order leaves unfilled by any path, so a later order reusing the
    // id does not inherit it. The caller links its own orders: there is no
    // owner argument, and while the order lives its (symbol, id) names one
    // owner. The gateway makes ids per participant.
    void registerOco(SymbolId symbolId, OrderId a, OrderId b);

    // ─── Risk, fees & compliance (opt-in) ────────────────────────────
    // Multi-tier pre-trade risk: map a trader into its strategy/account/firm
    // hierarchy and set per-tier limits. Once any mapping/limit is set the
    // pre-trade check runs in the order path and fills accrue to every tier.
    void mapParticipant(ParticipantId trader, uint64_t strategyId,
                        uint64_t accountId, uint64_t firmId);
    void setRiskTierLimits(RiskTier tier, uint64_t entityId, const TierLimits& limits);
    int64_t riskNetPosition(RiskTier tier, uint64_t entityId) const;
    int64_t riskWorkingQty(RiskTier tier, uint64_t entityId, Side side) const;
    // Maker-taker fees: configure schedules; query accrued net fees.
    void setDefaultFeeSchedule(const FeeSchedule& s);
    void setParticipantFeeSchedule(ParticipantId p, const FeeSchedule& s);
    int64_t accruedFee(ParticipantId p) const;
    // CAT-style audit trail: enable capture; inspect / export records.
    void enableAuditTrail(bool on = true);
    size_t auditRecordCount() const;
    std::string auditTrailJsonl() const;

    // Market data
    MarketDataSnapshot getSnapshot(SymbolId symbolId, size_t depth = 10);

    // Auction
    void uncross(SymbolId symbolId);

    // Coordinated state transition: switch every listed symbol's trading
    // state atomically (under booksMutex_). Real venues open and close
    // groups of symbols together — the equity universe at 9:30, an
    // options class at 9:30:30, etc. Without batched transitions, a
    // client iterating symbols and calling setTradingState individually
    // could have one symbol still matching while a sibling has already
    // halted, producing observably-inconsistent market states.
    //
    // Symbols not registered are skipped silently. A book refuses a
    // transition off the session table (OrderBook::setTradingState), and a
    // refusal is not journaled. Returns the count of listed books now in
    // `state`.
    size_t setTradingStateBatch(const std::vector<SymbolId>& symbols,
                                TradingState state);

    // Begin the trading session for `tradingDate` (days since 1970-01-01):
    // PreOpen. A book closed earlier the same date, or later, stays in
    // PostClose (decision 7). SessionScheduler's pre-open calls it. Returns
    // the count of listed books now in PreOpen.
    size_t beginTradingSession(const std::vector<SymbolId>& symbols,
                               uint32_t tradingDate);

    // Convenience: uncross a group of symbols atomically. Same rationale
    // as setTradingStateBatch — opening/closing auctions across a group
    // should produce a single set of trades, not interleaved per-symbol
    // partial uncrosses.
    size_t uncrossBatch(const std::vector<SymbolId>& symbols);

    // Reopen every book currently in a volatility auction now: run its
    // reopening cross and return it to continuous trading. Returns the
    // count of books reopened. The engine also reopens each one by itself
    // once it has run its dwell (OrderBook::volatilityAuctionDue), from the
    // expiry hook: the ExpireCheck sweep in async mode, expireOrders() in
    // sync mode.
    size_t resumeVolatilityAuctions();

    // End the trading session for `symbols`: move them to PostClose (which
    // runs the closing cross from AuctionClose), then cancel — and journal —
    // every DAY order on them. The explicit session-end command; a process
    // stop is not one. SessionScheduler's close calls it. A book that
    // refuses PostClose (PreOpen, AuctionOpen) keeps its DAY orders. Returns
    // the number of DAY orders cancelled.
    size_t endTradingSession(const std::vector<SymbolId>& symbols);

    // A DAY order with no expiryTime ends with the session, here. With no
    // session end scheduled nothing would end it — it rested as GTC — so
    // while this is false submitOrder refuses one (PRIOR-7), and any MOC or
    // LOC, which executes only at the close. True by default,
    // for an in-process owner that ends sessions itself; OrderEngine sets it
    // false, and a SessionScheduler sets it true.
    void setSessionEndScheduled(bool scheduled) {
        sessionEndScheduled_.store(scheduled, std::memory_order_release);
    }

    // Expire the GTD/DAY orders due at `currentTime`: each worker its own
    // books in async mode (queued, not awaited), here in sync mode.
    void expireOrders(uint64_t currentTime);

    // Journal/Persistence
    // False when the journal opened a file it could not read: a format
    // mismatch, or every record failing at once. The Journal already refuses
    // to APPEND in that state, so the file is safe — but recovery still yields
    // nothing, and starting anyway means serving an EMPTY BOOK while the real
    // resting orders sit unreadable on disk. The caller decides; src/main.cpp
    // treats it as fatal.
    //
    // Not [[nodiscard]]: 45 of the 46 call sites are tests that legitimately
    // do not care, and making them all churn to silence a warning would be
    // noise. The one production call site checks it.
    //
    // `policy` decides WHEN an append reaches the disk, and so what an ack can
    // promise. GroupCommit (the default) batches 64 entries in user space, so an
    // order is acknowledged before it is durable and kill -9 can lose it.
    // Immediate syncs every entry inside the append: on the sync path the ack is
    // sent after submitOrder returns, so by then the order is on disk — at the
    // cost of one fsync per order, serialised.
    bool enableJournal(const std::string& path,
                       Journal::SyncPolicy policy = Journal::SyncPolicy::GroupCommit);

    // Access the underlying Journal (null if enableJournal not called).
    Journal* getJournal() { return journal_.get(); }
    // Whether a restart would find the journal's file under its name; nothing
    // when the journal is in use just now (its next commit looks too). Any thread.
    std::optional<bool> journalFileIsThere() const {
        std::unique_lock<std::mutex> lock(journalMutex_, std::try_to_lock);
        if (!lock) return std::nullopt;
        return !journal_ || journal_->fileIsThere();
    }
    // Journal::haltIfIdleFileGone, for a standby. False too when the journal is
    // in use just now. Any thread.
    bool haltIfIdleJournalGone() {
        std::unique_lock<std::mutex> lock(journalMutex_, std::try_to_lock);
        return lock && journal_ && journal_->haltIfIdleFileGone();
    }

    // ── C4: durable client acknowledgements ─────────────────────────────────
    //
    // Off by default. While off, behaviour is exactly as before: fills reach
    // the client from inside book->addOrder(), before the journal entry behind
    // them has even been appended, let alone synced. That is bounded-loss —
    // GroupCommit(64) can lose up to 63 orders whose fills clients already
    // acted on — and it is fast.
    //
    // On, a client sees nothing about an order until the journal entry for it
    // is on stable storage — for every request that journals: new orders,
    // cancels, modifies, replaces, and the expiry, kill and DAY sweeps (each
    // brackets its events with holdUntilDurable). That is what "acknowledged"
    // ought to mean at a venue, and it costs the commit interval on every
    // client-visible event.
    //
    // Returns false if the combination is not supported: the async submit path
    // acknowledges at enqueue, before matching has happened at all, so gating
    // the dispatch would leave that ack still undurable and claim a guarantee
    // this does not provide. Refusing is better than half of one.
    //
    // Under GroupCommit it is accepted and holds events, but the SubmitResult
    // is answered before the commit, so durableClientAcks() reports false
    // (DA-6). startAsync turns the gate off.
    bool enableDurableClientAcks(bool on);
    // True only when an accepted SubmitResult is on disk: the gate is on, the
    // engine is sync, and every append syncs before it returns (Immediate).
    bool durableClientAcks() const {
        return durabilityGate_.enabled() && !async_ && journal_ &&
               journal_->syncPolicy() == Journal::SyncPolicy::Immediate;
    }

    // Events held back waiting for a commit. Should sit near zero; a rising
    // value means the journal has stalled and clients are hearing nothing.
    size_t pendingDurableEvents() const { return durabilityGate_.pendingGroups(); }

    // Toggle replay mode across every registered book: a book in replay mode
    // re-applies records without re-emitting market data or order updates.
    // Leaving replay mode (the end of replayJournal) rebuilds every
    // participant's position-limit exposure from the restored books.
    void setReplayModeAllBooks(bool replay);

    // Replay journal to rebuild order book state (crash recovery). A standby
    // passes false: the books stay in replay mode, for the records that follow.
    // One held to a commit point then replays the checkpoint alone: which of the
    // records after it are committed is not known at boot.
    size_t replayJournal(bool finish = true);
    // Checkpoint orders replay could not put back, each logged as
    // checkpoint_restore_refused. A checkpoint is their only record, so
    // bootJournal refuses to start on any.
    size_t restoreRefusals() const { return restoreRefusals_; }
    // Journal entries the live engine applied and replay refused, each logged
    // as replay_entry_refused with its sequence number: an order it no longer
    // admits, a modify or replace it no longer applies. The recovered book is
    // then not the journaled one, so bootJournal refuses to start on any.
    size_t replayRefusals() const { return replayRefusals_; }

    // The replay itself, over records already read: what replayJournal runs on
    // this engine's journal, and TimeMachine on a prefix of a journal file.
    // Records whose sequence does not advance are skipped. Returns how many
    // were applied: a refused one is not (restoreRefusals, replayRefusals).
    size_t replayEntries(const std::vector<JournalEntry>& entries);

    // Its three steps, which a boot takes at once and a standby (Standby.h)
    // spreads over its life, so both apply a record with the same code.
    // beginReplay puts every book in replay mode; applyRecord applies the
    // record at log index `index`, false when the book refuses it (counted and
    // logged as above); finishReplay gives the books their own listeners back
    // and rebuilds what is derived from them (positions). One thread at a
    // time, and never while the workers run: beginReplay throws then.
    void beginReplay();
    bool applyRecord(uint64_t index, const JournalEntry& entry);
    void finishReplay();
    // Journal::appendReplicated under the append lock, moving durableIndex().
    // Not while the workers run: they append records of their own.
    bool appendReplicated(std::span<const JournalEntry> entries, std::string& err);
    // The same for Journal::truncateTo, and for the first record of a primary a
    // quorum elected: `term` on the journal, then a durable TermStart record.
    bool truncateReplicated(uint64_t index, std::string& err);
    bool beginTerm(uint64_t term, std::string& err);
    // Checkpoint now if the journal is past the thresholds below. For the
    // thread that applies records; the workers' appends ask by themselves.
    void checkpointIfDue() { maybeTriggerAutoCheckpoint(); }

    // Write full snapshot of all active orders to journal (checkpoint)
    void checkpoint();
    // The number of the checkpoint running now, from 1, or 0. Any thread.
    uint64_t checkpointInProgress() const {
        const uint64_t ended = checkpointsEnded_.load(std::memory_order_acquire);
        return checkpointsBegun_.load(std::memory_order_acquire) > ended ? ended + 1 : 0;
    }

    // Auto-checkpoint thresholds: a checkpoint is requested once the journal
    // holds this many committed entries, or this many bytes. Defaults 250,000
    // and 64 MiB. Set before start()/startAsync(); workers read them unlocked.
    void setCheckpointThresholds(size_t entries, size_t bytes) {
        checkpointThresholdEntries_ = entries;
        checkpointThresholdBytes_ = bytes;
    }
    // The same, for a file that must stay below `bytes`; never raises it.
    void limitCheckpointBytes(size_t bytes) {
        checkpointThresholdBytes_ = std::min(checkpointThresholdBytes_, bytes);
    }

    // Put what the journal has batched on disk now (roadmap 1.4-D3). The
    // thread that submits to a SYNC engine calls this before it idles, as
    // TcpGateway's event loop does: an append commits an aged batch, but only
    // when one happens. Async workers do it themselves before they park.
    void commitJournal();

    // Async only. Called on a worker after each request it runs, once that
    // request's journal appends have returned. What the request produced is
    // released to clients from here (TcpGateway::enableExecutionReports), so
    // nothing reaches anyone ahead of the entry behind it. Set before
    // startAsync and after enableJournal; unset costs one test per request.
    // The hook must sync what it releases (syncJournalForReports) within a
    // bounded number of steps: with one set, a worker's appends do not commit
    // by count or age (Journal::commitOnlyWhenAsked).
    void setStepEndHook(std::function<void(size_t threadIndex)> fn);

    // ── Records and reports ─────────────────────────────────────────────────
    // Every event a worker emits is caused by a journal record; these name it,
    // so what is told can be put in journal order (TcpGateway, "Report
    // streams"). Indexes are Journal::lastIndex()'s; 0 is no record.
    struct RecordRef { uint64_t index{0}; uint64_t time{0}; bool cancel{false}; };
    static constexpr uint64_t kNeverDurable = std::numeric_limits<uint64_t>::max();
    // On a worker, while it runs a request or its step-end hook: the record
    // whose events are being emitted now ({} before the request's first); the
    // step's first and latest records; and whether the request is one no
    // client awaits (a sweep, a kill, a session change).
    RecordRef currentRecord() const;
    struct StepRecords { uint64_t first{0}; uint64_t last{0}; bool control{false}; };
    StepRecords stepRecords() const;
    // On a worker: write the Outcome record of an update that has no record of
    // its own. {kNeverDurable} when the journal takes nothing more.
    RecordRef recordOutcome(SymbolId symbol, const OrderUpdate& u);
    // Every record up to this index is on stable storage, as far as the step
    // ends that synced know. Any thread.
    uint64_t durableIndex() const { return durableIndex_.load(std::memory_order_acquire); }
    // Sync every record appended before the call and bring durableIndex() to
    // them. Any thread; other writers append meanwhile, except on io_uring.
    // False: a cut-short write (a fault point) left some to be tried again.
    bool syncDurableIndex();
    // The record at which worker `w` may still emit: its current step's first
    // (for a control request, its latest, everything before which has been
    // emitted), 0 between steps. Read after durableIndex(): a record that
    // covers is then either open here or its step has been closed.
    uint64_t openRecord(size_t w) const { return steps_[w].open.load(std::memory_order_acquire); }
    // In the step-end hook, once the step's events are handed over.
    void closeStep(size_t w) { steps_[w].open.store(0, std::memory_order_release); }
    size_t workerCount() const { return numThreads_; }

    // Replay with events on: while replayJournal runs, `listener` hears what
    // each record causes, exactly as a live listener did, and is told each
    // record's index first. The engine's own observer hears nothing (positions
    // are rebuilt afterwards). nullptr, the default, replays silently.
    struct ReplayListener : EventListener {
        // `last`: the journal's last index. `whole`: it holds every record since
        // the first; false once a checkpoint has replaced some. `fileId`: which
        // journal it is (Journal::fileId).
        virtual void onReplayBegin(uint64_t last, bool whole, uint32_t fileId) = 0;
        virtual void onReplayRecord(uint64_t index, const JournalEntry& e) = 0;
    };
    void setReplayListener(ReplayListener* l) { replayListener_ = l; }

    // Asked before a checkpoint drops the records up to `index`: true once
    // nothing needs them (their reports are stored). It may block; false skips
    // this checkpoint. Called with no book or journal lock held.
    void setCheckpointGate(std::function<bool(uint64_t index)> gate) {
        std::lock_guard<std::mutex> lock(checkpointMutex_);
        checkpointGate_ = std::move(gate);
    }

    // ── Quorum replication (docs/HighAvailability.md 5; QuorumGate.h) ───────
    // Hold this node to `commit`: a checkpoint covers committed records only, a
    // follower's boot replays its checkpoint alone (Standby applies the rest as
    // it commits), and the order port (TcpGateway) and Standby take their
    // release point from here. Before bootJournal; it must outlive the engine.
    // Never called, nothing changes.
    void setCommitPoint(CommitPoint* commit) { commitPoint_ = commit; }
    CommitPoint* commitPoint() const { return commitPoint_; }
    // How long a checkpoint, or a stopping order port, waits for a quorum before
    // it goes on without: the checkpoint skipped, the answers never given.
    void setCommitWait(std::chrono::milliseconds wait) { commitWait_ = wait; }
    // True once the records through `index` are committed; false when this node
    // is deposed or the wait above ends. True at once without a commit point.
    bool awaitCommitted(uint64_t index) const;
    // A follower's: its books hold the journal's records only through `at`, so a
    // checkpoint covers those and keeps every record after them. Nullopt (the
    // default): they hold all of it.
    void setAppliedThrough(std::optional<LogPosition> at) { appliedThrough_ = at; }

    // Whether every entry appended so far is on stable storage, making it so
    // first under a policy that batches. False once the journal has halted:
    // what produced those entries must never be shown. True with no journal.
    bool syncJournalForReports();

    // Async only: positions in worker `w`'s request ring, for a caller that
    // answers a request once the step end that ran it says so (TcpGateway, D7).
    // After an accepted submitOrder/Cancel/Modify/CancelReplace,
    // lastQueuedEnd() is that request's position + 1, for the calling thread;
    // in the step-end hook, requestsTaken(w) is the position + 1 of the
    // request that just ran. requestsQueued(w) is every position claimed so
    // far, and requestsDone(w) counts the requests whose step end returned.
    static uint64_t lastQueuedEnd() { return tlsQueuedEnd_; }
    uint64_t requestsQueued(size_t w) const { return requestQueues_[w]->pushedCount(); }
    uint64_t requestsTaken(size_t w) const { return requestQueues_[w]->poppedCount(); }
    uint64_t requestsDone(size_t w) const {
        return threadStats_[w].processed.load(std::memory_order_acquire);
    }
    // In the step-end hook: the next request for this worker is already in its
    // ring, so a sync now could wait and cover it too. False once stopAsync
    // has closed the ring (what follows may be its Shutdown, which runs no
    // step end).
    bool moreQueued(size_t w) const {
        return !requestQueues_[w]->empty() &&
               (threadStats_[w].admission.load(std::memory_order_acquire) & kQueueClosed) == 0;
    }

    // Every symbol added so far. Not while symbols are being added.
    const std::vector<SymbolId>& symbolIds() const { return symbolIds_; }
    // The worker that owns `symbol`'s book. Async only.
    size_t workerOf(SymbolId symbol) const { return getThreadIndex(symbol); }

    // Async stats (aggregates across all threads)
    uint64_t getSubmittedCount() const;
    uint64_t getProcessedCount() const;

    void setMaxPushRetries(uint32_t retries) { maxPushRetries_ = retries; }
    uint64_t getDroppedCount() const { return droppedCount_.load(std::memory_order_relaxed); }
    // Control-plane enqueues that had to wait for ring space. Never indicates a
    // drop — control messages cannot be dropped — but a persistently rising
    // value means the ring is undersized for the offered load.
    uint64_t getControlSpinCount() const { return controlSpins_.load(std::memory_order_relaxed); }

    // End-to-end latency tracking (ingress → processing complete)
    const LatencyTracker& getE2ELatency(size_t threadIndex) const { return e2eLatency_[threadIndex]; }
    // Aggregate across all threads
    LatencyTracker getAggregateE2ELatency() const;

    // Per-participant rate limiting (bounds queue depth → bounds tail latency)
    void setRateLimit(uint64_t ratePerSec, uint64_t burstSize) {
        rateLimiter_.setDefaultRate(ratePerSec, burstSize);
    }
    RateLimiter& getRateLimiter() { return rateLimiter_; }
    uint64_t getRateLimitedCount() const { return rateLimitedCount_.load(std::memory_order_relaxed); }

    // Queue-depth backpressure: reject new orders when any target queue exceeds
    // this fraction of capacity (0.0 = disabled, 0.8 = reject at 80% full).
    // This puts a hard ceiling on queuing delay: maxDepth * avgProcessingTime.
    void setBackpressureThreshold(double fraction) { bpThresholdFraction_ = fraction; }
    double getBackpressureThreshold() const { return bpThresholdFraction_; }
    uint64_t getBackpressureRejectCount() const { return bpRejectCount_.load(std::memory_order_relaxed); }

    // ─── Hot-path pre-trade risk controls (P2-8 … P2-11) ─────────────────────
    // All checks below are O(1), lock-free (atomic ops only) and allocation-free
    // on the accept path. Each control is opt-in: it does nothing until configured
    // at startup, so the existing hot path is unchanged when unused. Per-id state
    // lives in fixed-size arrays indexed by participant/symbol id. submitOrder
    // rejects participant ids at or above MAX_PARTICIPANTS (InvalidFieldValue),
    // as do submitModify and submitCancelReplace for their requester;
    // symbol ids at or above MAX_RISK_SYMBOLS have no fat-finger slot, so
    // setFatFingerLimits / setReferencePrice throw std::out_of_range for them
    // (MIDS-12: they were dropped silently).
    static constexpr size_t MAX_PARTICIPANTS = kMaxParticipants;  // ledger / OTR array bound
    static constexpr size_t MAX_RISK_SYMBOLS = 256;   // fat-finger array bound

    // P2-8 Kill switch. setKillSwitch(true) is callable from a monitoring thread
    // while the matching thread is busy: it publishes the flag first (so new
    // orders are rejected immediately) THEN cancels all resting orders.
    void setKillSwitch(bool engaged);
    bool isKillSwitchActive() const {
        return killSwitchActive_.load(std::memory_order_acquire);
    }

    // P2-9 Position limits. The limit bounds the position each side could reach
    // if everything working on it filled: filled + working buys, and working
    // sells - filled. Working orders on opposite sides do not net: either side
    // can fill alone. 0 = unlimited, and the ledger still keeps count once any
    // limit is set. Set one before traffic; see rebuildPositionsLocked.
    void setPositionLimit(ParticipantId pid, int64_t maxAbsPosition);
    // Filled net position ± working quantity. Kept once a limit is set, and
    // rebuilt from the books after a replay whether or not one is.
    int64_t getPosition(ParticipantId pid) const;
    // The ledger behind it. Working on a side is the sum of the remaining
    // quantity of that participant's live orders on that side, queued ones
    // included; filled is the signed net of its executions.
    int64_t getWorkingQty(ParticipantId pid, Side side) const;
    int64_t getFilledPosition(ParticipantId pid) const;

    // P2-10 Fat-finger, per instrument. maxQty / maxNotional 0 = unset;
    // maxDeviationPct 0 = unset (e.g. 0.10 for ±10% around the reference price).
    void setFatFingerLimits(SymbolId sym, Quantity maxQty,
                            double maxDeviationPct, int64_t maxNotional);
    // Seed / override the reference price used by the ±deviation band. It is
    // otherwise tracked automatically from the last trade on that symbol.
    void setReferencePrice(SymbolId sym, Price px);  // throws past MAX_RISK_SYMBOLS

    // P2-11 Order-to-trade ratio throttle (per participant, shared limit/window).
    // maxRatio 0 = disabled. A participant whose orders/trades over the rolling
    // window exceeds maxRatio (after at least minOrders in the window) is throttled
    // until the window rolls forward.
    void setOtrLimit(double maxRatio, uint64_t windowMs, uint64_t minOrders);
    // Inject a clock for the OTR rolling window (defaults to nowNs()). Enables
    // deterministic tests of the engage/release transition.
    void setRiskClock(ClockFn clock) { riskClock_ = std::move(clock); }

    // Risk-control rejection counters (observability / tests).
    uint64_t getKillSwitchRejectCount() const {
        return killSwitchRejects_.load(std::memory_order_relaxed);
    }
    uint64_t getPositionRejectCount() const {
        return positionRejects_.load(std::memory_order_relaxed);
    }
    uint64_t getFatFingerRejectCount() const {
        return fatFingerRejects_.load(std::memory_order_relaxed);
    }
    uint64_t getOtrRejectCount() const {
        return otrRejects_.load(std::memory_order_relaxed);
    }

    // ─── Phase 4: Graduated Kill Switch ──────────────────────────────
    GraduatedKillSwitch& getKillSwitch() { return killSwitch_; }
    const GraduatedKillSwitch& getKillSwitch() const { return killSwitch_; }

    // ─── Phase 4: Capacity Monitor ──────────────────────────────────
    // Live in async mode: startAsync() installs the resource-query callbacks
    // and starts the monitor thread, stopAsync() stops it. Configure it
    // (thresholds, an AlertDispatcher, an IncidentLogger) BEFORE startAsync —
    // every setter here writes state the monitor thread reads unsynchronised.
    CapacityMonitor& getCapacityMonitor() { return capacityMonitor_; }

    // The legacy single-symbol interface (processOrder/cancelOrder/uncross/
    // getVWAP without a SymbolId, all implicitly symbol 0) was removed: it had
    // no caller anywhere in src, tests or benchmarks, and llvm-cov confirmed
    // every one of them at 0.00%. Covering unused compatibility surface would
    // have manufactured a coverage number instead of confidence.

enum class RiskValidationResult : uint8_t {
    NotValidated,
    Passed,
    Failed
};

// Private helper methods inside class MatchingEngine:
private:
    void ensureDefaultSymbol();
    // Raw symbol registration. ASSUMES bookMutex_ is already held by the
    // caller. addSymbol() is the public, self-locking wrapper; internal callers
    // that already hold bookMutex_ use this form to avoid re-locking the
    // non-recursive mutex.
    void addSymbolLocked(SymbolId symbolId, MatchAlgorithm algo = MatchAlgorithm::PriceTime);
    void workerLoop(size_t threadIndex);
    // commitJournal() once the batch's oldest entry is past the commit delay.
    void commitJournalIfDue();
    void processRequest(size_t threadIndex, const OrderRequest& req);
    // Session control: apply a TradingState / Uncross request to its book,
    // journal it, and run OCO on the cross's fills. Returns the journal append
    // ordinal (0 = not journaled). Runs on the book's owning thread.
    uint64_t applySessionControl(const OrderRequest& req);
    // Journal a breaker trip that addOrder just made (H3). journalMutex_ held.
    void logBreakerTrip(SymbolId symbolId, TradingState before, TradingState after);
    // Route one session-control request: to the owning worker in async mode
    // (the caller then waitForDrain()s), applied here in sync mode.
    void routeSessionControl(SymbolId symbolId, OrderRequest::Type type,
                             TradingState state = TradingState::Continuous,
                             uint32_t tradingDate = 0);
    size_t transitionBatch(const std::vector<SymbolId>& symbols, TradingState state,
                           uint32_t tradingDate);
    void maybeTriggerAutoCheckpoint();
    // D1: sequence ids come from a thread-local block allocator in the .cpp;
    // no id is handed out before a durable Counters record covers it.
    uint64_t nextSequenceId();
    void leaseSequenceIds(uint64_t through);
    std::atomic<uint64_t> sequenceLease_{0};   // highest id a record covers
    size_t restoreRefusals_ = 0;               // see restoreRefusals()
    size_t replayRefusals_ = 0;                // see replayRefusals()
    // Tags this engine's id blocks: a thread's block is only used by the
    // engine whose lease covers it, never by the next engine on that thread.
    inline static std::atomic<uint64_t> seqOwnerTags_{0};
    const uint64_t seqOwnerTag_ = seqOwnerTags_.fetch_add(1, std::memory_order_relaxed) + 1;
    // Apply a Counters record (replay): `book` is its symbol's
    // book, or null when the record names none.
    void restoreCounters(OrderBook* book, const JournalEntry& e);
    // Resolve a Cancel/Modify/CancelReplace record to the book that holds it.
    OrderBook* bookHoldingOrder(SymbolId recorded, OrderId orderId);
    // Whether a miss in the recorded book scans the others: only for a LEGACY
    // journal (MIDS-10); replayJournal sets it from the file's epoch.
    bool replayScansAllBooks_ = true;
    // waitIfBusy: false skips when another checkpoint is in flight (it is
    // doing the same job); true waits for it and then runs. See the .cpp.
    void checkpointInternal(bool alreadyDrained, bool waitIfBusy = false);
    // THR-13: async checkpoints run on this low-priority thread, not on a
    // worker. Started by startAsync(), joined by stopAsync().
    void checkpointLoop();
    std::thread       checkpointThread_;
    std::atomic<bool> checkpointThreadStop_{false};
    // A checkpoint's consistent cut on the async path: every worker stopped
    // between two requests while the books are copied, so the copy is exactly
    // the journal's entries up to that moment. Workers test cutRequested_ once
    // per loop and wait in holdForCut().
    // False when a worker has not come within kCutWait: it is stuck in a
    // request, and until resumeWorkersAfterCut() the others wait for nothing.
    static constexpr std::chrono::seconds kCutWait{5};
    bool pauseWorkersForCut(bool giveUp);
    void resumeWorkersAfterCut();
    void holdForCut();
    std::atomic<bool>       cutRequested_{false};
    std::mutex              cutMutex_;
    std::condition_variable cutCv_;
    size_t                  workersAtCut_{0};   // guarded by cutMutex_
    void rebuildThreadSymbolIndex();
    // Point capacityMonitor_ at the engine's real resource counters. Called
    // from startAsync() once the queues exist and BEFORE the monitor thread
    // starts, because installing a std::function under a running monitor
    // would race with the thread reading it.
    void installCapacityCallbacks();

    FlatHashMap<SymbolId, std::unique_ptr<OrderBook>> books_{64};
    std::vector<SymbolId> symbolIds_;
    std::vector<std::vector<SymbolId>> symbolsByThread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> sessionEndScheduled_{true};  // see setSessionEndScheduled
    std::unique_ptr<Journal> journal_;
    DurabilityGate           durabilityGate_;
    std::function<void(size_t)> stepEndHook_;
    static thread_local uint64_t tlsQueuedEnd_;   // lastQueuedEnd()
    // One worker's request in progress (records and reports, above). `open` is
    // stored under journalMutex_ with the append it names, so whoever sees that
    // record durable sees it open; the rest is the worker's own.
    struct alignas(64) Step {
        std::atomic<uint64_t> open{0};
        RecordRef cause;            // what the events emitted now belong to
        uint64_t first{0}, last{0};
        bool control{false};
    };
    std::unique_ptr<Step[]> steps_;
    static thread_local Step* tlsStep_;           // null off the workers
    std::atomic<uint64_t> durableIndex_{0};
    void noteRecordLocked(bool causesWhatFollows = true);   // journalMutex_ held
    ReplayListener* replayListener_{nullptr};
    std::function<bool(uint64_t)> checkpointGate_;          // under checkpointMutex_
    CommitPoint* commitPoint_{nullptr};
    std::chrono::milliseconds commitWait_{5000};
    std::optional<LogPosition> appliedThrough_;             // the applying thread's
    // Replay: silence the book's own listeners, or put `replayListener_` in
    // their place; and back.
    void beginReplay(OrderBook& book);
    // The book a record names, made (and in replay mode) if there is none yet.
    OrderBook* replayBook(SymbolId symbolId);
    void endReplay();
    size_t applyEntries(const std::vector<JournalEntry>& entries);   // begin, then each record
    std::vector<std::pair<OrderBook*, EventListener*>> replayed_;
    // Index of the record before the first replayed; below 0 when a checkpoint's
    // image has more records than the journal has numbered.
    int64_t replayBase_{0};
    // Atomic because Journal's io_uring path fires onDurable_ from its reaper
    // thread. The callback now only publishes here; draining the gate is the
    // order-processing thread's job. See enableDurableClientAcks.
    std::atomic<uint64_t>    durableEntries_{0};  // running total reported durable
    // Close the gate group a request opened with durabilityGate_.beginOrder():
    // hold what it emitted until journal entry `appendOrdinal` is durable, or
    // release it now when the request journaled nothing (0).
    void holdUntilDurable(uint64_t appendOrdinal);
    // D4: the journal hit a real write error and writes nothing more, so the
    // engine takes no new request until a restart (Journal::halt()).
    bool journalHalted() const { return journal_ && journal_->halted(); }
    std::atomic<bool> booksFrozen_{false};
    // P3-6: set by gracefulShutdown() to refuse NEW orders while draining.
    // Reset on start()/startAsync() so an engine can be restarted in-process.
    std::atomic<bool> shuttingDown_{false};

    // Thread safety for sync-mode expiry timer
    mutable std::mutex bookMutex_;
    mutable std::mutex journalMutex_;
    // One checkpoint at a time: they all build the same <journal>.tmp outside
    // journalMutex_. Never held while taking a drain; see checkpointInternal.
    std::mutex checkpointMutex_;
    std::atomic<uint64_t> checkpointsBegun_{0};
    std::atomic<uint64_t> checkpointsEnded_{0};

    // Async mode (Thread Pool). Atomic: producers read it on every submit
    // while stopAsync() clears it.
    std::atomic<bool> async_{false};

    // Backstop exit for workers, checked ONLY when a worker's queue is empty.
    // stopAsync() delivers shutdown in-band so it queues behind existing work
    // and nothing is lost; but that push spins until it succeeds, so a worker
    // whose ring stayed full would wedge shutdown forever. This lets such a
    // worker leave once it has drained everything, without the message.
    std::atomic<bool> workersShouldStop_{false};
    size_t numThreads_{1};
    // The CPU worker i pins itself to, -1 for none. Written by startAsync()
    // before it starts the workers, read once by each.
    std::vector<int> workerCpus_;
    std::vector<int> workerCores_;   // setWorkerCores(); empty = the allowed mask
    std::vector<std::unique_ptr<MpscQueue<OrderRequest>>> requestQueues_;
    std::vector<std::thread> workerThreads_;
    std::unique_ptr<std::atomic<uint64_t>[]> queueWakeups_;
    
    struct alignas(64) ThreadStats {
        std::atomic<uint64_t> submitted{0};
        std::atomic<uint64_t> processed{0};
        // Set once, as the worker's last act. Deliberately NOT updated per
        // request: this line is the hot path's own, and the shutdown
        // diagnostic below reconstructs what it needs from submitted/processed
        // rather than paying a store per order for state only a hang reads.
        std::atomic<bool>     exited{false};
        // LF-5 admission gate: producers currently inside a push to this
        // queue, plus kQueueClosed once stopAsync() has shut it. See admit().
        std::atomic<uint64_t> admission{0};
    };
    std::unique_ptr<ThreadStats[]> threadStats_;
    static constexpr uint64_t kQueueClosed = uint64_t{1} << 63;

    // Report a slow shutdown after this long, then again on each interval.
    std::chrono::milliseconds shutdownReportInterval_{5000};

    // Wait for every worker to leave workerLoop(), reporting what is still
    // running each interval. Returns once they are all out.
    void awaitWorkerExit();

    // The per-order counters live in threadStats_ above and NOWHERE ELSE.
    //
    // There used to be three engine-wide atomics here — submittedTotal_,
    // processedTotal_, nextSubmitSequence_ — RMW'd on every single order. They
    // were padded apart behind a build flag on a false-sharing theory, which
    // could never have worked: the cost is not the neighbours sharing a line,
    // it is that ONE line is fetch_add'd by all N producers (submitted) and one
    // by all N workers (processed). At 8 threads that line ping-pongs 8 ways no
    // matter what surrounds it.
    //
    // They existed only for cold readers — getSubmittedCount/getProcessedCount,
    // waitForDrain, the checkpoint trigger — all of which now sum
    // threadStats_[] at read time. An O(numThreads) sum on a cold path is free;
    // two contended RMWs per order are not. Sequence ids come from a
    // thread-local block allocator in the .cpp (see nextSequenceId).

    // Backpressure (Gap 7)
    uint32_t maxPushRetries_{1000};
    std::atomic<uint64_t> droppedCount_{0};
    // Times a control-plane enqueue had to spin on a full ring (C5 telemetry).
    std::atomic<uint64_t> controlSpins_{0};

    // Per-thread end-to-end latency trackers
    std::unique_ptr<LatencyTracker[]> e2eLatency_;

    // Per-participant rate limiter (applied at ingress before enqueue)
    RateLimiter rateLimiter_;
    std::atomic<uint64_t> rateLimitedCount_{0};

    // Queue-depth backpressure
    double bpThresholdFraction_{0.0};  // 0 = disabled
    std::atomic<uint64_t> bpRejectCount_{0};

    // Automated expiry timer (Gap 3)
    std::thread expiryThread_;
    std::atomic<bool> expiryRunning_{false};
    uint64_t expiryIntervalMs_{1000};
    ClockFn expiryClock_;
    std::atomic<bool> checkpointPending_{false};
    size_t checkpointThresholdEntries_{250000};
    size_t checkpointThresholdBytes_{64 * 1024 * 1024};

    // ─── Phase 4 Compliance ──────────────────────────────────────────
    GraduatedKillSwitch killSwitch_;
    // Books the kill switch halted, so it resumes only those. Under bookMutex_.
    std::vector<SymbolId> killHalted_;
    // Those of them, and of the ones it just let go, whose worker has yet to
    // make the change. Under bookMutex_.
    std::vector<SymbolId> killHaltsMoving_;
    std::vector<SymbolId> recordedKillHalts() const;
    // One bringing of the books in line at a time, its wait for the workers
    // included: one that began while another's halt or resume was still queued
    // would read a state about to change. Taken before bookMutex_; no worker
    // needs it.
    std::mutex killHaltsMutex_;
    void syncKillSwitchHalts();
    // The switch's participant and symbol scopes survive a restart, as
    // setKillSwitch's flag does: journaled on every change (the ChangeFn),
    // written by a checkpoint, put back by replay.
    void journalGraduatedKill();
    static void writeGraduatedKill(Journal& journal, const GraduatedKillSwitch::PersistentState& state,
                                   const std::vector<SymbolId>& switchHalted);
    void restoreGraduatedKill(const JournalEntry& e, GraduatedKillRecord kind);
    CapacityMonitor capacityMonitor_;

    // Internal helper: push to specific thread's queue with backpressure
    bool enqueueSafe(size_t threadIndex, const OrderRequest& req);
    bool pushWithBackpressure(size_t threadIndex, const OrderRequest& req);
    // What a submit whose enqueue failed tells the client: the engine is
    // stopping, or the queue is full.
    RejectReason enqueueRejectReason() const {
        return running_.load(std::memory_order_acquire) ? RejectReason::QueueBackpressure
                                                        : RejectReason::EngineStopped;
    }

    // LF-5 admission gate in front of each queue. Every producer push goes
    // through admit()/leave(); stopAsync() closes the gates and waits for the
    // producers already inside before it touches the queues. admit() is false
    // once the queue is closed; true obliges exactly one leave().
    bool admit(size_t threadIndex);
    void leave(size_t threadIndex);

    // C5: control-plane enqueue that CANNOT be dropped. enqueueSafe gives up
    // after maxPushRetries_ and returns false; the three safety-control call
    // sites ignored that, so under load a kill switch could reject new orders
    // while every resting order stayed live — the worst partial state a safety
    // control can reach. This spins until the push lands, which is safe because
    // the consumer only stops draining at Shutdown, so a full ring is always
    // transient. stopAsync() has always done exactly this; the control plane
    // now shares one implementation with it.
    //
    // Deliberately the SAME ring as order flow, not a side channel: a sweep
    // must be processed after every order already in flight. On a separate
    // queue it could overtake them, they would land after the sweep, and they
    // would survive it — reintroducing the bug this fixes.
    void enqueueControl(size_t threadIndex, const OrderRequest& req);
    // Bounded variant; see the definition. Returns false if the ring stayed
    // full, in which case nothing was enqueued and no counters moved.
    bool tryEnqueueControl(size_t threadIndex, const OrderRequest& req,
                           uint64_t maxSpins = 1'000'000);

    // Resting orders for `pid` across every book, or all orders when pid is
    // kKillAllParticipants. Takes each book's bookLock_ — a plain std::mutex,
    // so exclusively — which is what makes it safe to call from the control
    // thread while workers run, at the cost of stalling matching on each book
    // for the length of its walk. Control-plane only.
    size_t countResting(ParticipantId pid);

    // Enqueue a KillSwitch sweep on every worker, drain, then verify by
    // recount that nothing survived; re-sweeps if it did. Returns survivors
    // still resting after the bounded reconciliation (0 on success).
    size_t sweepAndVerify(ParticipantId pid);
    // Ask one worker to expire its books' orders due at `currentTime`.
    void queueExpiry(size_t worker, uint64_t currentTime);
    // The DAY sweep's async form: a DaySweep request per symbol to its owning
    // worker, drain, verify by recount as sweepAndVerify does. Returns the
    // count the workers cancelled.
    size_t sweepDayOrdersOnWorkers(const std::vector<SymbolId>& symbols);
    // Cancel `book`'s DAY orders, each journaled first and logged; stops at a
    // halted journal. Collects under bookLock_, so the caller must not hold it.
    size_t cancelDayOrdersOf(OrderBook& book, uint64_t& appendOrdinal);
    // DAY orders resting on `symbols`, each book walked under its bookLock_.
    size_t countDayOrders(const std::vector<SymbolId>& symbols);
    // One async DAY sweep at a time, so the count its workers add up here is
    // its own. Taken before bookMutex_; held across the drain, which no worker
    // needs it for.
    std::mutex daySweepMutex_;
    std::atomic<size_t> daySweepCancelled_{0};
    size_t getThreadIndex(SymbolId symbolId) const;

    // ─── OCO contingent-order plumbing ───────────────────────────────
    // Per-book engine-side observer. Buffers (a) ids of orders that executed
    // — drained to drive OCO sibling-cancellation — and (b) executed trades —
    // drained to drive fees, hierarchical-risk position accrual, and the CAT
    // audit trail. Each buffer is gated by its own atomic so the hot path
    // stays free when its feature is unused. A book is driven by exactly one
    // worker thread, so the buffers are single-threaded.
    struct OcoBookListener : EventListener {
        MatchingEngine* engine = nullptr;                 // for hot-path risk fill accrual
        const std::atomic<bool>* ocoActive = nullptr;     // gates the executed buffer
        const std::atomic<bool>* tradesActive = nullptr;  // gates the trades buffer
        // This symbol's OCO links (MIDS-2): an order id is unique among a
        // book's live orders, not across books, so a link is scoped to the
        // book. Guarded by contingencyMutex_.
        ContingencyManager oco;
        // Legs that executed, in book order, for driveOco to cancel their
        // siblings. (A leg leaving unfilled ends its link in onOrderUpdate.)
        // Appended under the book's lock by whichever thread reports the
        // order: in async mode the book's worker; on a sync engine, the
        // caller's thread that runs the request or a sweep (kill switch,
        // expiry, session end), which may not be the one that drains.
        // Drained outside that lock, so it has its own. Only taken while OCO
        // is active.
        std::mutex executedMutex;
        std::vector<OrderId> executed;
        std::vector<Trade>   trades;
        // Persistent drain buffers reused across driveOco cycles. The drain
        // swaps these with executed/trades and clear()s them (keeping
        // capacity), so a buffer with reserved storage is always swapped back
        // into executed/trades — eliminating the per-cycle reallocation the
        // old swap-with-a-local pattern incurred. Touched only by the symbol's
        // owning worker thread (matching + drain run on the same thread).
        std::vector<OrderId> firedScratch;
        std::vector<Trade>   tradesScratch;
        void onOrderUpdate(const OrderUpdate& u) override;
        void onTrade(const Trade& t) override;
        void onWorkingReleased(ParticipantId p, Side side, Quantity qty) override {
            if (!engine) return;
            engine->releaseWorking(p, side, qty);
            engine->releaseHierarchical(p, side, qty);
        }
        RejectReason onAmend(const Order& o, Price newPrice, Quantity newTotal,
                             Quantity newLeaves) override {
            return engine ? engine->admitAmend(o, newPrice, newTotal, newLeaves)
                          : RejectReason::None;
        }
    };
    // Drain a book's observer after a request: OCO sibling cancels, then the
    // trade-driven consumers (fees / risk accrual / audit).
    void driveOco(SymbolId symbolId, OrderBook* book);
    // An engine-initiated cancel (kill, DAY, OCO sibling): journaled FIRST,
    // then applied, as the expiry sweep does. False, book untouched, when the
    // journal is or has just become halted. `appendOrdinal` takes the entry's.
    bool cancelJournaledFirst(OrderBook& book, OrderId id, uint64_t& appendOrdinal);
    // A new order through OrderBook::addOrder, recorded first (RecordFn).
    AddOrderResult addOrderRecorded(OrderBook& book, const OrderRequest& req,
                                    uint64_t& appendOrdinal);
    // Its record alone: true with no journal, false when the journal refuses.
    // The book's expiry hook, so an expiry is recorded before it is applied.
    bool journalCancel(OrderId id, SymbolId symbolId, uint64_t& appendOrdinal);
    // Whether `book`'s volatility auction has run its dwell; its first tick is
    // recorded (OrderBook::volatilityAuctionDue).
    bool volatilityAuctionDue(OrderBook& book, SymbolId symbolId, uint64_t now);
    // Worker thread, async cancel/modify/replace: tell the book's listener how
    // it ended, since its submitter was answered before it ran. None: the
    // order's state after it took effect (nothing if the order is gone; the
    // book reported that). Otherwise the refusal, with the order's unchanged
    // state, or Rejected when there is no such order of the requester's.
    void reportAmendOutcome(OrderBook& book, OrderId id, RejectReason refused);
    // Write-ahead for a request the book has decided to apply (RecordFn).
    template <typename Append>
    bool appendFirst(Append&& append, uint64_t& appendOrdinal);
    // P2-10's notional cap for an order valued off the book (OrderBook::
    // notionalPrice): the submit-time check cannot read a worker-owned book, so
    // this runs on the book's thread, on both paths (STP-12).
    RejectReason checkBookValuedNotional(const OrderBook& book, SymbolId sym, ParticipantId pid,
                                         Side side, OrderType type, Price price, Quantity qty,
                                         Price stopPrice, Price stopLimitPrice, Price trailAmount);
    // The sync path's driveOco, after the request as the worker's is. Returns
    // the journal ordinal its events wait behind: past any sibling cancel the
    // drain journaled, if the request journaled at all.
    uint64_t driveOcoSync(SymbolId symbolId, OrderBook* book, uint64_t appendOrdinal);
    // Pre-trade hierarchical risk gate; true = admit, with `reserve` added to
    // the working quantity at every tier (TLA-5). No-op (true) when risk is
    // not configured. Both paths: the worker at apply time, the sync path
    // before the book, and an amendment from inside the book.
    // `referencePrice` is the mid (an NBBO proxy) or 0 to skip the band.
    bool preTradeRiskCheck(ParticipantId trader, Side side, Price price, Quantity qty,
                           Price referencePrice, Quantity reserve);
    // Give back hierarchical working quantity. No-op until risk is configured.
    void releaseHierarchical(ParticipantId pid, Side side, Quantity qty);

    std::mutex contingencyMutex_;  // guards each OcoBookListener::oco
    std::atomic<bool> ocoActive_{false};
    FlatHashMap<SymbolId, std::unique_ptr<OcoBookListener>> ocoListeners_{64};

    // Risk / fees / compliance components (opt-in; gated to keep the hot path
    // free until configured). Each has its own mutex — they are touched from
    // worker threads (drain) and reader threads (admin getters).
    FeeEngine feeEngine_;
    CatReporter catReporter_;
    HierarchicalRiskManager riskManager_;
    mutable std::mutex feeMutex_;
    mutable std::mutex catMutex_;
    mutable std::mutex riskMutex_;
    std::atomic<bool> feesActive_{false};
    std::atomic<bool> riskActive_{false};
    std::atomic<bool> catActive_{false};
    std::atomic<bool> observersActive_{false};  // any trade-driven consumer enabled

    // ─── Hot-path pre-trade risk controls state (P2-8 … P2-11) ───────────────
    // Feature gates. Loaded (relaxed) on the accept path; when all are false the
    // only added cost is a couple of atomic loads. anyRiskActive_ additionally
    // gates the per-fill onTrade accrual hook.
    std::atomic<bool> killSwitchActive_{false};      // P2-8
    std::atomic<bool> positionLimitsActive_{false};  // P2-9
    std::atomic<bool> fatFingerActive_{false};       // P2-10
    std::atomic<bool> otrActive_{false};             // P2-11
    std::atomic<bool> anyRiskActive_{false};         // gates onRiskFill()

    // P2-9 reservation ledger, roadmap 1.9 I2: signed filled net, and per side
    // how far the position could go that way if everything working there filled
    // (working + filled in that direction), plus the per-participant limit (0 =
    // unlimited). Admission adds an order's whole quantity to its side before it
    // reaches a book, a fill takes its quantity off the other side, and whatever
    // leaves without trading comes back through OcoBookListener::onWorkingReleased.
    std::atomic<int64_t> filled_[MAX_PARTICIPANTS]{};
    std::atomic<int64_t> reach_[MAX_PARTICIPANTS][2]{};  // [pid][sideIndex]
    std::atomic<int64_t> positionLimit_[MAX_PARTICIPANTS]{};
    static constexpr size_t sideIndex(Side side) { return side == Side::Buy ? 0 : 1; }

    // P2-10 fat-finger per-symbol config + reference (last-trade) price.
    std::atomic<uint64_t> ffMaxQty_[MAX_RISK_SYMBOLS]{};          // 0 = unset
    std::atomic<int64_t>  ffMaxDeviationBps_[MAX_RISK_SYMBOLS]{}; // basis points; 0 = unset
    std::atomic<int64_t>  ffMaxNotional_[MAX_RISK_SYMBOLS]{};     // 0 = unset
    std::atomic<int64_t>  refPrice_[MAX_RISK_SYMBOLS]{};          // last trade / seed; 0 = none

    // P2-11 OTR rolling window, per participant.
    std::atomic<uint64_t> otrWindowStart_[MAX_PARTICIPANTS]{};
    std::atomic<uint64_t> otrOrders_[MAX_PARTICIPANTS]{};
    std::atomic<uint64_t> otrTrades_[MAX_PARTICIPANTS]{};
    double   otrMaxRatio_{0.0};                    // 0 = disabled
    uint64_t otrWindowNs_{1'000'000'000ull};       // 1s default
    uint64_t otrMinOrders_{20};
    ClockFn  riskClock_;                           // OTR window clock (default nowNs)

    // Rejection counters (observability).
    std::atomic<uint64_t> killSwitchRejects_{0};
    std::atomic<uint64_t> positionRejects_{0};
    std::atomic<uint64_t> fatFingerRejects_{0};
    std::atomic<uint64_t> otrRejects_{0};

    // Sentinel participant id meaning "all participants" for the async
    // KillSwitch request path (cancel every resting order, not one trader's).
    static constexpr ParticipantId kKillAllParticipants =
        std::numeric_limits<ParticipantId>::max();

    // Combined pre-trade risk gate (fat-finger, position, OTR). Returns
    // RejectReason::None to admit, with `reserve` added to the ledger: every
    // later refusal owes a releaseWorking. A new order reserves its qty, an
    // amendment its growth. Kill switch is checked separately (first).
    RejectReason checkRiskControls(SymbolId sym, ParticipantId pid, Side side,
                                   Price price, Quantity qty, OrderType type,
                                   Quantity reserve);
    // GW-2: the engine's admission controls for a replace or modify, from
    // inside the book (OcoBookListener::onAmend).
    RejectReason admitAmend(const Order& o, Price newPrice, Quantity newTotal,
                            Quantity newLeaves);
    // Reserve qty against the limit in one atomic step (THR-3); false, reserving
    // nothing, if that would breach it.
    bool tryReserveWorking(ParticipantId pid, Side side, Quantity qty);
    // Give back what a refused or departed order held. No-op until a limit is set.
    void releaseWorking(ParticipantId pid, Side side, Quantity qty);
    // A fill turns qty of a participant's working quantity into position.
    void settleFill(ParticipantId pid, Side side, Quantity qty);
    // Recompute every position from the books after they were restored from
    // journal state, which drives them directly: neither the reservations above
    // nor the fill accrual below ran. Caller holds bookMutex_.
    void rebuildPositionsLocked();
    // Per-fill accrual: last-trade price, taker position, OTR trade counts.
    void onRiskFill(const Trade& t);
    // Cancel every resting order of `pid` across all books, or every resting
    // order when pid is kKillAllParticipants — journaling each cancel and
    // releasing its exposure. Sync path of both kill switches. Returns the count.
    uint64_t cancelAllRestingOrders(ParticipantId pid);
    // P3-6: cancel every DAY order across all books (session end), journaling +
    // logging each so a restart does not restore them. Returns the count. In
    // async mode each book's worker cancels its DAY orders (OrderRequest::
    // Type::DaySweep) and this returns once they have; a sync engine sweeps
    // here, on the caller's thread.
    size_t cancelDayOrders();
    size_t cancelDayOrders(const std::vector<SymbolId>& symbols);
    uint64_t riskNow() const;
    void logRiskReject(const char* control, SymbolId sym, ParticipantId pid,
                       RejectReason reason);
};

} // namespace OrderMatcher
