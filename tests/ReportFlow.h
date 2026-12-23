#pragma once
// A random flow over several books, and the report streams it leaves, for tests
// that compare a live venue with whoever reads its journal afterwards
// (ReportDeterminismTest, StandbyBookEqualsPrimaryTest).

#include "GatewayStreamClient.h"   // CHECK
#include "MatchingEngine.h"
#include "ReportStore.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <iterator>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace reportflow {
using namespace OrderMatcher;

constexpr size_t kSymbols = 4;
constexpr ParticipantId kParticipants = 5;   // 1..5
inline std::string show(const Trade& t) {
    char b[200];
    std::snprintf(b, sizeof b, "trade %" PRIu64 " %" PRIu64 "x%" PRIu64 " px %" PRId64 " qty %" PRIu64
                  " side %d seq %" PRIu64 " cross %d",
                  t.tradeId, t.buyOrderId, t.sellOrderId, static_cast<int64_t>(t.price), t.quantity,
                  static_cast<int>(t.aggressorSide), t.sequenceNumber, t.auctionCross);
    return b;
}
inline std::string show(const OrderUpdate& u) {
    char b[200];
    std::snprintf(b, sizeof b, "update %" PRIu64 " status %d filled %" PRIu64 " left %" PRIu64
                  " last %" PRId64 " why %d seq %" PRIu64,
                  u.orderId, static_cast<int>(u.status), u.filledQty, u.remainingQty,
                  static_cast<int64_t>(u.lastFillPrice), static_cast<int>(u.rejectReason),
                  u.sequenceNumber);
    return b;
}

inline void configure(MatchingEngine& e) {
    for (SymbolId s = 0; s < kSymbols; ++s) {
        e.addSymbol(s, s == 3 ? MatchAlgorithm::ProRata : MatchAlgorithm::PriceTime);
        OrderBook& b = *e.getOrderBook(s);
        b.setPriceRange(1, 4000);
        b.setSTPMode(1, STPMode::CancelResting);
        b.setSTPMode(2, STPMode::DecreaseAndCancel);
    }
}

inline uint64_t wallNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

// One symbol's traffic. Ids repeat now and then (a duplicate is refused), and
// a third of the amendments name an order long gone or never sent.
inline void trade(MatchingEngine& e, SymbolId s, uint32_t seed, int requests) {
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

struct Stream { std::vector<GatewayResponse> r; };

inline Stream streamOf(const ReportStore& s, ParticipantId p) {
    Stream out;
    (void)s.read(p, 1, s.last(p), [&](const GatewayResponse& r, const GatewayReportStream& at) {
        CHECK(at.streamSeq == out.r.size() + 1, "a gap in a stored stream");
        out.r.push_back(r);
    });
    CHECK(out.r.size() == s.last(p), "a stored report does not read back");
    return out;
}

inline std::string show(const GatewayResponse& r) {
    Trade t = r.trade;
    return "type " + std::to_string(static_cast<int>(r.type)) + " id " + std::to_string(r.orderId) +
           " why " + std::to_string(static_cast<int>(r.rejectReason)) + " seqId " +
           std::to_string(r.sequenceId) + " | " + show(t) + " at " + std::to_string(t.timestamp) +
           " | " + show(r.orderUpdate) + " at " + std::to_string(r.orderUpdate.timestamp);
}

inline void sameStreams(const ReportStore& live, const ReportStore& again, size_t atLeast) {
    for (ParticipantId p = 1; p <= kParticipants; ++p) {
        const Stream a = streamOf(live, p), b = streamOf(again, p);
        for (size_t i = 0; i < std::min(a.r.size(), b.r.size()); ++i) {
            if (show(a.r[i]) == show(b.r[i])) continue;
            std::fprintf(stderr, "participant %d, number %zu\n  live   %s\n  replay %s\n",
                         static_cast<int>(p), i + 1, show(a.r[i]).c_str(), show(b.r[i]).c_str());
            CHECK(false, "the replay numbers another report there");
        }
        if (a.r.size() != b.r.size())
            std::fprintf(stderr, "participant %d: %zu reports live, %zu replayed\n",
                         static_cast<int>(p), a.r.size(), b.r.size());
        CHECK(a.r.size() == b.r.size(), "one stream is longer than the other");
        CHECK(a.r.size() >= atLeast, "the flow gave every participant reports");
    }
}

}  // namespace reportflow
