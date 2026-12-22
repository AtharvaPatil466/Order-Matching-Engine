// ReportDeterminismTest — what the order port tells its participants is a
// function of the journal (lane reports; "Report streams" in TcpGateway.h).
//
// WHAT WAS WRONG. Replay ran with events off, and a report's number was the
// order in which worker threads happened to finish: two participants' orders on
// two symbols were numbered one way live and could not be numbered at all from
// the journal. A refusal the worker decides (post-only, FOK, a cancel of an
// unknown id) had no record, so nothing could make its report again.
//
// WHAT IS PINNED. A random flow of every order type, amendments, refusals,
// expiries, kill switches and auctions runs on several books and workers, live,
// behind the order port with a report store. Then a second engine replays the
// journal with events on. Per book, both told the same events, field for field;
// per participant, the store the replay fills is the live one, number for
// number and time for time. With the report queue at its size, and at 16
// slots, where it overflows and spills.

#include "GatewayStreamClient.h"   // CHECK
#include "MatchingEngine.h"
#include "ReportRebuild.h"
#include "ReportStore.h"
#include "StructuredLog.h"
#include "TempPath.h"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace OrderMatcher;

namespace {

constexpr size_t kSymbols = 4;
constexpr size_t kWorkers = 3;
constexpr ParticipantId kParticipants = 5;   // 1..5

std::string show(const Trade& t) {
    char b[200];
    std::snprintf(b, sizeof b, "trade %" PRIu64 " %" PRIu64 "x%" PRIu64 " px %" PRId64 " qty %" PRIu64
                  " side %d seq %" PRIu64 " cross %d",
                  t.tradeId, t.buyOrderId, t.sellOrderId, static_cast<int64_t>(t.price), t.quantity,
                  static_cast<int>(t.aggressorSide), t.sequenceNumber, t.auctionCross);
    return b;
}
std::string show(const OrderUpdate& u) {
    char b[200];
    std::snprintf(b, sizeof b, "update %" PRIu64 " status %d filled %" PRIu64 " left %" PRIu64
                  " last %" PRId64 " why %d seq %" PRIu64,
                  u.orderId, static_cast<int>(u.status), u.filledQty, u.remainingQty,
                  static_cast<int64_t>(u.lastFillPrice), static_cast<int>(u.rejectReason),
                  u.sequenceNumber);
    return b;
}

// Every event of one book, as text, times left out: an event's own is the
// clock's when it happened, and a report carries its record's instead.
struct Tape {
    std::vector<std::string> lines;
    void trade(const Trade& t) { lines.push_back(show(t)); }
    void update(const OrderUpdate& u) { lines.push_back(show(u)); }
    void level(const MarketDataUpdate& u) {
        lines.push_back("level " + std::to_string(static_cast<int>(u.action)) + " " +
                        std::to_string(static_cast<int>(u.side)) + " " +
                        std::to_string(u.level.price) + " " +
                        std::to_string(u.level.totalQuantity) + " seq " +
                        std::to_string(u.sequenceNumber));
    }
    void visible(const BookVisibleUpdate& u) {
        lines.push_back("visible " + std::to_string(static_cast<int>(u.action)) + " " +
                        std::to_string(u.orderId) + " " + std::to_string(u.quantity) + " seq " +
                        std::to_string(u.sequenceNumber));
    }
    void uncross(const UncrossReport& r) {
        lines.push_back("uncross " + std::to_string(r.volume) + " first " +
                        std::to_string(r.firstTradeId));
    }
    void state(const TradingStateUpdate& u) {
        lines.push_back("state " + std::to_string(static_cast<int>(u.state)));
    }
};

struct TapeListener : EventListener {
    Tape tape;
    void onTrade(const Trade& t) override { tape.trade(t); }
    void onOrderUpdate(const OrderUpdate& u) override { tape.update(u); }
    void onMarketData(const MarketDataUpdate& u) override { tape.level(u); }
    void onBookVisible(const BookVisibleUpdate& u) override { tape.visible(u); }
    void onUncross(const UncrossReport& r) override { tape.uncross(r); }
    void onTradingState(const TradingStateUpdate& u) override { tape.state(u); }
};

// The replay's events, split by the book of the record being replayed.
struct TapingRebuild : ReportRebuild {
    using ReportRebuild::ReportRebuild;
    std::vector<Tape> books = std::vector<Tape>(kSymbols);
    SymbolId now{0};
    void onReplayRecord(uint64_t index, const JournalEntry& e) override {
        now = e.symbolId;
        ReportRebuild::onReplayRecord(index, e);
    }
    void onTrade(const Trade& t) override { books[now].trade(t); ReportRebuild::onTrade(t); }
    void onOrderUpdate(const OrderUpdate& u) override {
        books[now].update(u);
        ReportRebuild::onOrderUpdate(u);
    }
    void onMarketData(const MarketDataUpdate& u) override { books[now].level(u); }
    void onBookVisible(const BookVisibleUpdate& u) override { books[now].visible(u); }
    void onUncross(const UncrossReport& r) override { books[now].uncross(r); }
    void onTradingState(const TradingStateUpdate& u) override { books[now].state(u); }
};

void configure(MatchingEngine& e) {
    for (SymbolId s = 0; s < kSymbols; ++s) {
        e.addSymbol(s, s == 3 ? MatchAlgorithm::ProRata : MatchAlgorithm::PriceTime);
        OrderBook& b = *e.getOrderBook(s);
        b.setPriceRange(1, 4000);
        b.setSTPMode(1, STPMode::CancelResting);
        b.setSTPMode(2, STPMode::DecreaseAndCancel);
    }
}

uint64_t wallNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

// One symbol's traffic. Ids repeat now and then (a duplicate is refused), and
// a third of the amendments name an order long gone or never sent.
void trade(MatchingEngine& e, SymbolId s, uint32_t seed, int requests) {
    std::mt19937 rng(seed);
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    OrderId next = 1;
    for (int i = 0; i < requests; ++i) {
        const ParticipantId p = 1 + static_cast<ParticipantId>(pick(kParticipants));
        const OrderId own = next > 1 ? 1 + static_cast<OrderId>(rng() % next) : 1;
        const OrderId some = gatewayOrderId(p, own * 10 + s);
        const Price px = 1000 + pick(21) - 10;
        const Quantity qty = 1 + static_cast<Quantity>(pick(50));
        const int what = pick(100);
        if (what < 12) {
            (void)e.submitCancel(s, some, p);
        } else if (what < 20) {
            (void)e.submitModify(s, some, qty / 2, p);
        } else if (what < 30) {
            (void)e.submitCancelReplace(s, some, px, qty, p);
        } else {
            static constexpr OrderType kTypes[] = {
                OrderType::Limit, OrderType::Limit, OrderType::Limit, OrderType::Limit,
                OrderType::IOC, OrderType::FOK, OrderType::Market, OrderType::PostOnly,
                OrderType::Iceberg, OrderType::Stop, OrderType::StopLimit, OrderType::TrailingStop,
                OrderType::Pegged, OrderType::MOC, OrderType::LOC, OrderType::MIT, OrderType::Hidden};
            const OrderType type = kTypes[pick(static_cast<int>(std::size(kTypes)))];
            const OrderId id = pick(50) == 0 ? some : gatewayOrderId(p, next++ * 10 + s);
            const bool gtd = type == OrderType::Limit && pick(4) == 0;
            const Side side = pick(2) ? Side::Buy : Side::Sell;
            const Price stop = side == Side::Buy ? px + 3 : px - 3;
            (void)e.submitOrder(s, id, p, side, px, qty, type, stop,
                                type == OrderType::Iceberg ? std::max<Quantity>(1, qty / 3) : 0,
                                gtd ? TimeInForce::GTD : TimeInForce::GTC,
                                gtd ? wallNs() + 1'000'000 * static_cast<uint64_t>(1 + pick(20)) : 0,
                                px, type == OrderType::Pegged ? PegType::PrimaryPeg : PegType::None,
                                0, type == OrderType::TrailingStop ? 4 : 0,
                                pick(10) == 0 ? qty / 2 : 0);
        }
        if (i % 64 == 63) std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

// Names the record a replay refuses.
struct Refusals : StructuredSink {
    void log(const LogEvent& e) override {
        if (e.name != "replay_entry_refused") return;
        for (const auto& [key, value] : e.fields)
            std::fprintf(stderr, "%s=%s ", key.c_str(), value.c_str());
        std::fprintf(stderr, "refused by the replay\n");
    }
};

struct Stream { std::vector<GatewayResponse> r; };

Stream streamOf(const ReportStore& s, ParticipantId p) {
    Stream out;
    (void)s.read(p, 1, s.last(p), [&](const GatewayResponse& r, const GatewayReportStream& at) {
        CHECK(at.streamSeq == out.r.size() + 1, "a gap in a stored stream");
        out.r.push_back(r);
    });
    CHECK(out.r.size() == s.last(p), "a stored report does not read back");
    return out;
}

std::string show(const GatewayResponse& r) {
    Trade t = r.trade;
    return "type " + std::to_string(static_cast<int>(r.type)) + " id " + std::to_string(r.orderId) +
           " why " + std::to_string(static_cast<int>(r.rejectReason)) + " seqId " +
           std::to_string(r.sequenceId) + " | " + show(t) + " at " + std::to_string(t.timestamp) +
           " | " + show(r.orderUpdate) + " at " + std::to_string(r.orderUpdate.timestamp);
}

void sameStreams(const ReportStore& live, const ReportStore& again, size_t atLeast) {
    for (ParticipantId p = 1; p <= kParticipants; ++p) {
        const Stream a = streamOf(live, p), b = streamOf(again, p);
        for (size_t i = 0; i < std::min(a.r.size(), b.r.size()); ++i) {
            if (show(a.r[i]) == show(b.r[i])) continue;
            std::fprintf(stderr, "participant %d, number %zu\n  live   %s\n  replay %s\n",
                         static_cast<int>(p), i + 1, show(a.r[i]).c_str(), show(b.r[i]).c_str());
            CHECK(false, "the replay numbers another report there");
        }
        CHECK(a.r.size() == b.r.size(), "one stream is longer than the other");
        CHECK(a.r.size() >= atLeast, "the flow gave every participant reports");
    }
}

void aReplayTellsWhatTheLiveEngineTold(uint32_t seed, Journal::SyncPolicy policy, size_t queueSlots,
                                       int requests) {
    const std::string journal = uniqueTempPath("report_determinism.wal");
    const std::string liveStore = uniqueTempPath("report_determinism.live");
    const std::string againStore = uniqueTempPath("report_determinism.again");
    for (const auto& f : {journal, liveStore, againStore}) std::filesystem::remove(f);
    std::vector<TapeListener> liveBooks(kSymbols);
    {
        MatchingEngine engine;
        configure(engine);
        CHECK(engine.enableJournal(journal, policy), "journal");
        for (SymbolId s = 0; s < kSymbols; ++s)
            engine.getOrderBook(s)->setEventListener(&liveBooks[s]);
        TcpGateway gateway(engine);
        gateway.enableExecutionReports(queueSlots);
        std::string err;
        CHECK(gateway.openReportStore(liveStore, err), err.c_str());
        engine.startAsync(kWorkers);
        engine.startExpiryTimer(3);
        CHECK(gateway.start(0), "gateway start");
        std::vector<std::thread> flow;
        for (SymbolId s = 0; s < kSymbols; ++s)
            flow.emplace_back(trade, std::ref(engine), s, seed * 17 + s, requests);
        std::vector<SymbolId> all;
        for (SymbolId s = 0; s < kSymbols; ++s) all.push_back(s);
        for (int round = 0; round < 4; ++round) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            engine.setTradingStateBatch(all, TradingState::AuctionOpen);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            engine.setTradingStateBatch(all, TradingState::Continuous);
            engine.killSwitch(1 + static_cast<ParticipantId>(round) % kParticipants);
        }
        for (auto& t : flow) t.join();
        engine.setTradingStateBatch(all, TradingState::AuctionClose);
        engine.setTradingStateBatch(all, TradingState::PostClose);
        gateway.stop();
        engine.stopAsync();
        CHECK(gateway.reportsDropped() == 0, "a report was dropped: its number is gone");
    }

    ReportStore live, again;
    std::string err;
    CHECK(live.open(liveStore, err), err.c_str());
    CHECK(again.open(againStore, err), err.c_str());
    MatchingEngine engine;
    configure(engine);
    CHECK(engine.enableJournal(journal, policy), "journal, again");
    TapingRebuild rebuild(again);
    engine.setReplayListener(&rebuild);
    Refusals refusals;
    setObSink(&refusals);
    engine.replayJournal();
    setObSink(nullptr);
    engine.setReplayListener(nullptr);
    CHECK(engine.replayRefusals() == 0, "the replay refused a record");
    CHECK(rebuild.finish(err), err.c_str());

    for (SymbolId s = 0; s < kSymbols; ++s) {
        const auto& a = liveBooks[s].tape.lines;
        const auto& b = rebuild.books[s].lines;
        for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
            if (a[i] == b[i]) continue;
            std::fprintf(stderr, "book %d, event %zu\n  live   %s\n  replay %s\n",
                         static_cast<int>(s), i, a[i].c_str(), b[i].c_str());
            CHECK(false, "the replay told another event");
        }
        CHECK(a.size() == b.size(), "one book told more events than the other");
    }
    sameStreams(live, again, 50);
    std::printf("PASS seed %u, %s, %zu slots: %" PRIu64 " reports, %zu + %zu + %zu + %zu events\n",
                seed, policy == Journal::SyncPolicy::Immediate ? "Immediate" : "GroupCommit",
                queueSlots, live.reportsStored(), liveBooks[0].tape.lines.size(),
                liveBooks[1].tape.lines.size(), liveBooks[2].tape.lines.size(),
                liveBooks[3].tape.lines.size());
    for (const auto& f : {journal, liveStore, againStore}) std::filesystem::remove(f);
}

// A pegged order is priced off a book whose best bid is past its expiry. The
// bid's cancel is recorded ahead of the order, so replay applies it first: the
// order has to be admitted on the book that leaves. It was admitted on the one
// before, and a replay (and so the boot) refused its record.
void aPeggedOrderIsAdmittedOnTheBookItsRecordFinds() {
    const std::string journal = uniqueTempPath("report_peg.wal");
    const std::string liveStore = uniqueTempPath("report_peg.live");
    const std::string againStore = uniqueTempPath("report_peg.again");
    for (const auto& f : {journal, liveStore, againStore}) std::filesystem::remove(f);
    const auto peg = [](MatchingEngine& e, OrderId id) {
        CHECK(e.submitOrder(0, gatewayOrderId(2, id), 2, Side::Buy, 1006, 5, OrderType::Pegged, 0, 0,
                            TimeInForce::GTC, 0, 0, PegType::PrimaryPeg).isAccepted(), "submit");
        e.waitForDrain();
    };
    std::string err;
    {
        std::atomic<uint64_t> clock{1000};
        MatchingEngine engine;
        configure(engine);
        engine.setExpiryClock([&] { return clock.load(); });
        CHECK(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit), "journal");
        TcpGateway gateway(engine);
        gateway.enableExecutionReports();
        CHECK(gateway.openReportStore(liveStore, err), err.c_str());
        engine.startAsync(kWorkers);
        CHECK(gateway.start(0), "gateway start");
        CHECK(engine.submitOrder(0, gatewayOrderId(3, 1), 3, Side::Sell, 1000, 5,
                                 OrderType::Limit).isAccepted(), "the ask");
        CHECK(engine.submitOrder(0, gatewayOrderId(1, 1), 1, Side::Buy, 990, 5, OrderType::Limit, 0,
                                 0, TimeInForce::GTD, 2000).isAccepted(), "the only bid");
        engine.waitForDrain();
        clock = 3000;
        peg(engine, 1);   // no bid to peg to, and its own price crosses the ask: refused
        CHECK(engine.submitOrder(0, gatewayOrderId(1, 2), 1, Side::Buy, 980, 5,
                                 OrderType::Limit).isAccepted(), "a bid that stays");
        CHECK(engine.submitOrder(0, gatewayOrderId(1, 3), 1, Side::Buy, 990, 5, OrderType::Limit, 0,
                                 0, TimeInForce::GTD, 4000).isAccepted(), "a better one");
        engine.waitForDrain();
        clock = 5000;
        peg(engine, 2);   // pegs to the bid that stays
        gateway.stop();
        engine.stopAsync();
        const Order* o = engine.getOrderBook(0)->getOrder(gatewayOrderId(2, 2));
        CHECK(o && o->price == 980, "the second peg rests at the bid that is left");
        CHECK(!engine.getOrderBook(0)->getOrder(gatewayOrderId(2, 1)), "the first peg was refused");
    }
    ReportStore live, again;
    CHECK(live.open(liveStore, err) && again.open(againStore, err), err.c_str());
    MatchingEngine engine;
    configure(engine);
    CHECK(engine.enableJournal(journal, Journal::SyncPolicy::GroupCommit), "journal, again");
    ReportRebuild rebuild(again);
    engine.setReplayListener(&rebuild);
    engine.replayJournal();
    engine.setReplayListener(nullptr);
    CHECK(engine.replayRefusals() == 0, "the replay refused a pegged order the live book took");
    CHECK(rebuild.finish(err), err.c_str());
    sameStreams(live, again, 0);
    CHECK(live.last(2) == 2, "one refusal and one Accepted");
    for (const auto& f : {journal, liveStore, againStore}) std::filesystem::remove(f);
    std::puts("PASS aPeggedOrderIsAdmittedOnTheBookItsRecordFinds");
}

}  // namespace

int main() {
    aPeggedOrderIsAdmittedOnTheBookItsRecordFinds();
    for (uint32_t seed = 1; seed <= 4; ++seed)
        aReplayTellsWhatTheLiveEngineTold(seed, Journal::SyncPolicy::GroupCommit, 1u << 15, 1500);
    aReplayTellsWhatTheLiveEngineTold(5, Journal::SyncPolicy::GroupCommit, 16, 1500);
    aReplayTellsWhatTheLiveEngineTold(6, Journal::SyncPolicy::Immediate, 1u << 15, 200);
    return 0;
}
