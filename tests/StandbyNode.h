#pragma once
// A standby as OrderEngine boots one, without its sockets, and what two nodes
// must agree on: every order with all it carries, each book's counters, prices,
// session and event number, positions, kill switches (StandbyBookEqualsPrimary-
// Test, StandbyPromoteTest).

#include "JournalBoot.h"
#include "JournalTail.h"
#include "MatchingEngine.h"
#include "ReportFlow.h"
#include "ReportRebuild.h"
#include "ReportStore.h"
#include "Standby.h"
#include "TcpGateway.h"
#include "TempPath.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace reportflow {

inline int boot(MatchingEngine& e, const std::string& journal, bool follow) {
    std::string prog = "engine", flag = "--journal", value = journal;
    char* argv[] = {prog.data(), flag.data(), value.data(), nullptr};
    return bootJournal(e, 3, argv, Journal::SyncPolicy::GroupCommit, follow);
}

// Every node's configuration, limits included: a live venue counts a
// participant's position only under one.
inline void configureNode(MatchingEngine& e) {
    configure(e);
    for (ParticipantId p = 1; p <= kParticipants; ++p) e.setPositionLimit(p, 1'000'000);
}

struct StandbyNode {
    MatchingEngine engine;
    std::unique_ptr<ReportStore> store = std::make_unique<ReportStore>();
    ReportRebuild rebuild{*store, true};
    std::unique_ptr<Standby> standby;
    bool linkStopped{false};
    std::function<bool(uint64_t&, std::string&)> vote;   // set before promote()
    int rc{0};
    std::string err;

    // Boots; ok() says whether it follows.
    StandbyNode(const std::string& journal, const std::string& storePath,
                std::function<bool(std::string&)> open = nullptr,
                size_t checkpointAt = 250000, CommitPoint* commit = nullptr) {
        configureNode(engine);
        if (commit) engine.setCommitPoint(commit);
        engine.setCheckpointThresholds(checkpointAt, size_t{1} << 40);
        if (!store->open(storePath, err)) return;
        engine.setReplayListener(&rebuild);
        if ((rc = boot(engine, journal, true)) != 0) return;
        standby = std::make_unique<Standby>(engine, &rebuild);
        if (!standby->start({[this] { linkStopped = true; }, nullptr, std::move(open),
                             [this](uint64_t& t, std::string& e) { return vote(t, e); }}, err))
            standby.reset();
    }
    bool ok() const { return standby != nullptr; }
};

// Every record of a journal that has one in the log, in order.
inline std::vector<JournalEntry> logOf(const std::string& journal) {
    std::vector<JournalEntry> out;
    for (const JournalEntry& e : Journal(journal).readAll(true, true))
        if (e.logIndex != 0) out.push_back(e);
    return out;
}

inline std::string stateOf(const MatchingEngine& e) {
    std::ostringstream o;
    for (SymbolId s = 0; s < kSymbols; ++s) {
        const OrderBook& b = *e.getOrderBook(s);
        const auto prices = b.checkpointPricesLocked();
        o << "book " << s << " trade " << b.nextTradeIdLocked() << " event " << b.nextEventSequence()
          << " arrival " << b.nextArrivalLocked() << " last " << prices.lastTrade << "x"
          << prices.lastTradeQty << " ref " << prices.reference << " state "
          << static_cast<int>(b.getTradingState()) << " begun " << b.sessionBegun() << " "
          << b.sessionDate() << " prehalt " << static_cast<int>(b.preHaltState()) << "\n";
        b.forEachOrderLocked([&](const Order& r) {
            // Trigger fields only where something reads them, as
            // CheckpointEquivalenceTest compares them: a checkpoint keeps none
            // of a stop that has fired, and an iceberg's slice in one of them.
            const bool stop = r.type == OrderType::Stop || r.type == OrderType::StopLimit ||
                              r.type == OrderType::MIT || r.type == OrderType::TrailingStop;
            o << "  order " << r.id << " of " << r.participantId << " side "
              << static_cast<int>(r.side) << " px " << r.price << " left " << r.remainingQty
              << " cum " << r.cumQty << " vis "
              << (r.type == OrderType::Iceberg ? r.visibleQty : 0) << " type "
              << static_cast<int>(r.type) << " tif " << static_cast<int>(r.timeInForce) << " exp "
              << r.expiryTime << " stop " << (stop ? r.stopPrice : 0) << "/"
              << (r.type == OrderType::StopLimit ? r.stopLimitPrice : 0) << "/"
              << (stop && r.isStopTriggered) << " trail " << r.trailAmount << "/"
              << (r.type == OrderType::TrailingStop ? r.trailRefPrice : 0) << " disp " << r.displayQty
              << " min " << r.minQty << " hid " << r.isHidden << " at " << r.arrivalSeq << "\n";
        });
        b.forEachPeggedOrderLocked([&](const Order& r) { o << "  peg " << r.id << "\n"; });
        b.forEachReleasedLocLocked([&](OrderId id) { o << "  loc " << id << "\n"; });
        std::vector<std::string> positions;
        b.forEachPositionLocked([&](const OrderBook::ParticipantPosition& p) {
            positions.push_back("  position " + std::to_string(p.participant) + " " +
                                std::to_string(p.netPosition) + " trades " +
                                std::to_string(p.tradesExecuted) + "\n");
        });
        std::sort(positions.begin(), positions.end());
        for (const auto& p : positions) o << p;
        const MarketDataSnapshot d = b.getSnapshot(10);
        for (size_t i = 0; i < d.bidCount; ++i)
            o << "  bid " << d.bids[i].price << "x" << d.bids[i].totalQuantity << "\n";
        for (size_t i = 0; i < d.askCount; ++i)
            o << "  ask " << d.asks[i].price << "x" << d.asks[i].totalQuantity << "\n";
    }
    for (ParticipantId p = 1; p <= kParticipants; ++p)
        o << "participant " << p << " filled " << e.getFilledPosition(p) << " working "
          << e.getWorkingQty(p, Side::Buy) << "/" << e.getWorkingQty(p, Side::Sell) << "\n";
    o << "killed " << e.isKillSwitchActive();
    const auto g = e.getKillSwitch().persistentState();
    for (const auto& [p, f] : g.throttles) o << " throttle " << p << " " << f;
    for (SymbolId s : g.haltedSymbols) o << " halted " << s;
    o << " global " << g.globalHalt << "\n";
    return o.str();
}

inline void sameState(const std::string& want, const std::string& got, const std::string& where) {
    if (want == got) return;
    std::istringstream a(want), b(got);
    std::string x, y;
    while (true) {
        const bool more = static_cast<bool>(std::getline(a, x)), also = static_cast<bool>(std::getline(b, y));
        if (!more && !also) break;
        if (x == y && more == also) continue;
        std::fprintf(stderr, "%s\n  primary %s\n  standby %s\n", where.c_str(), x.c_str(), y.c_str());
        break;
    }
    CHECK(false, "the standby is not where the primary is");
}

// ── A primary, whole and cut ─────────────────────────────────────────────────

struct NodeFiles {
    std::string journal, store;
    explicit NodeFiles(const std::string& name)
        : journal(uniqueTempPath("standby_" + name + ".wal")), store(journal + ".reports") {
        clear();
    }
    ~NodeFiles() { clear(); }
    void clear() const {
        for (const char* end : {"", ".term", ".standby", ".reports", ".tmp", ".torn"})
            std::filesystem::remove(journal + end);
    }
};

// Runs the venue over `f`, and returns the state it ends in.
inline std::string livePrimary(const NodeFiles& f, uint32_t seed, int requests, bool cleanStop) {
    MatchingEngine engine;
    configureNode(engine);
    auto store = std::make_unique<ReportStore>();
    std::string err;
    CHECK(store->open(f.store, err), err.c_str());
    ReportRebuild rebuild(*store);
    engine.setReplayListener(&rebuild);
    CHECK(boot(engine, f.journal, false) == 0, "the primary boots");
    engine.setReplayListener(nullptr);
    CHECK(rebuild.finish(err), err.c_str());
    TcpGateway gateway(engine);
    gateway.enableExecutionReports();
    CHECK(gateway.adoptReportStore(std::move(store), err), err.c_str());
    engine.startAsync(3);
    engine.startExpiryTimer(3);
    CHECK(gateway.start(0), "gateway start");
    std::vector<std::thread> flow;
    for (SymbolId s = 0; s < kSymbols; ++s)
        flow.emplace_back(trade, std::ref(engine), s, seed * 17 + s, requests);
    std::vector<SymbolId> all;
    for (SymbolId s = 0; s < kSymbols; ++s) all.push_back(s);
    for (int round = 0; round < 3; ++round) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        engine.setTradingStateBatch(all, TradingState::AuctionOpen);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        engine.setTradingStateBatch(all, TradingState::Continuous);
        engine.killSwitch(1 + static_cast<ParticipantId>(round) % kParticipants);
        engine.getKillSwitch().throttle(4, 0.5);
        engine.getKillSwitch().haltSymbol(2);
        engine.setKillSwitch(true);
        engine.setKillSwitch(false);
        engine.getKillSwitch().reset();
    }
    for (auto& t : flow) t.join();
    engine.getKillSwitch().throttle(5, 0.25);
    engine.getKillSwitch().haltSymbol(1);
    engine.stopExpiryTimer();
    engine.waitForDrain();
    gateway.stop();
    const std::string state = stateOf(engine);
    if (cleanStop) (void)engine.gracefulShutdown();
    engine.stopAsync();
    CHECK(gateway.reportsDropped() == 0, "a report was dropped: its number is gone");
    return state;
}

// The primary cut at `through`: its journal ends there, and it boots.
struct CutPrimary {
    NodeFiles f;
    MatchingEngine engine;
    ReportStore store;
    CutPrimary(const std::string& journal, uint64_t through) : f("cut") {
        std::filesystem::copy_file(journal, f.journal);
        if (std::filesystem::exists(journal + ".term"))
            std::filesystem::copy_file(journal + ".term", f.journal + ".term");
        std::filesystem::resize_file(f.journal, sizeof(JournalFileHeader) + through * sizeof(JournalEntry));
        configureNode(engine);
        std::string err;
        CHECK(store.open(f.store, err), err.c_str());
        ReportRebuild rebuild(store);
        engine.setReplayListener(&rebuild);
        CHECK(boot(engine, f.journal, false) == 0, "the cut primary boots");
        engine.setReplayListener(nullptr);
        CHECK(rebuild.finish(err), err.c_str());
    }
};

inline std::string stateNow(StandbyNode& n) {
    n.engine.finishReplay();   // positions are worked out here
    std::string s = stateOf(n.engine);
    n.engine.beginReplay();
    return s;
}

}  // namespace reportflow
