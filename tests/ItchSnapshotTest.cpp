// ItchSnapshotTest — a late joiner can get the book.
//
//   ItchBookMirrorTest: the feed-side mirror, built only from the feed's own
//     messages, holds what a subscriber that saw every message holds, in time
//     priority within each level ('A' joins the back, 'E'/'C'/'X' keep the
//     place, 'U' is a new order at the back, the resync marker and 'S' 'O'
//     clear), and remembers the next sequence after the last message applied.
//
// The reference subscriber here (RefBooks) is ItchBookReplay's rules kept in
// arrival order: a flat vector per locate, linear scans, strict about drift.

#include "ItchBookMirror.h"
#include "ItchProtocol.h"
#include "WireBytes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace OrderMatcher;

namespace {

// ── Hand-built ITCH frames ──────────────────────────────────────────────────

std::string frame(const uint8_t* b, size_t n) { return std::string(reinterpret_cast<const char*>(b), n); }

std::string sysEvent(uint16_t loc, char code) {
    uint8_t b[ITCH_SIZE_SYSTEM_EVENT];
    return frame(b, encodeSystemEvent(b, loc, 0, 1, code));
}
std::string directory(uint16_t loc) {
    uint8_t b[ITCH_SIZE_STOCK_DIRECTORY];
    return frame(b, encodeStockDirectory(b, loc, 0, 2, loc - 1));
}
std::string action(uint16_t loc, char state) {
    uint8_t b[ITCH_SIZE_TRADING_ACTION];
    return frame(b, encodeTradingAction(b, loc, 0, 3, loc - 1, state));
}
std::string add(uint16_t loc, uint64_t ref, Side side, uint32_t shares, uint32_t price) {
    uint8_t b[ITCH_SIZE_ADD_ORDER];
    return frame(b, encodeAddOrder(b, loc, 0, 4, ref, side, shares, loc - 1, price));
}
std::string executed(uint16_t loc, uint64_t ref, uint32_t shares) {
    uint8_t b[ITCH_SIZE_ORDER_EXECUTED];
    return frame(b, encodeOrderExecuted(b, loc, 0, 5, ref, shares, 1));
}
std::string executedPx(uint16_t loc, uint64_t ref, uint32_t shares) {
    uint8_t b[ITCH_SIZE_ORDER_EXECUTED_PX];
    return frame(b, encodeOrderExecutedWithPrice(b, loc, 0, 6, ref, shares, 1, true, 7));
}
std::string cancel(uint16_t loc, uint64_t ref, uint32_t shares) {
    uint8_t b[ITCH_SIZE_ORDER_CANCEL];
    return frame(b, encodeOrderCancel(b, loc, 0, 7, ref, shares));
}
std::string del(uint16_t loc, uint64_t ref) {
    uint8_t b[ITCH_SIZE_ORDER_DELETE];
    return frame(b, encodeOrderDelete(b, loc, 0, 8, ref));
}
std::string trade(uint16_t loc) {
    uint8_t b[ITCH_SIZE_TRADE];
    return frame(b, encodeTrade(b, loc, 0, 9, 0, Side::Buy, 5, loc - 1, 100, 1));
}
// ITCH 5.0 Order Replace: 0 'U', 1 locate, 3 tracking, 5 timestamp, 11 original
// ref, 19 new ref, 27 shares, 31 price. 35 bytes.
std::string replace(uint16_t loc, uint64_t oldRef, uint64_t newRef, uint32_t shares, uint32_t price) {
    uint8_t b[ITCH_SIZE_ORDER_REPLACE];
    b[0] = ITCH_MT_ORDER_REPLACE;
    writeU16BE(b + 1, loc);
    writeU16BE(b + 3, 0);
    writeU48BE(b + 5, 10);
    writeU64BE(b + 11, oldRef);
    writeU64BE(b + 19, newRef);
    writeU32BE(b + 27, shares);
    writeU32BE(b + 31, price);
    return frame(b, sizeof b);
}

const uint8_t* bytes(const std::string& m) { return reinterpret_cast<const uint8_t*>(m.data()); }

// ── The reference subscriber ────────────────────────────────────────────────

struct RefOrder {
    uint64_t ref;
    char     side;
    uint32_t shares;
    uint32_t price;
    bool operator==(const RefOrder& o) const {
        return ref == o.ref && side == o.side && shares == o.shares && price == o.price;
    }
};

std::ostream& operator<<(std::ostream& os, const RefOrder& o) {
    return os << "#" << o.ref << " " << o.side << " " << o.shares << "@" << o.price;
}

RefOrder orderOf(const uint8_t* a) {
    return {readU64BE(a + 11), static_cast<char>(a[19]), readU32BE(a + 20), readU32BE(a + 32)};
}

// What a subscriber that applies every message holds, per locate, in arrival
// order: ItchBookReplay's rules ('E' to zero stays until its 'D'; a 'D' for an
// unknown order is nothing; a reduction for one, or past the shares, throws).
struct RefBooks {
    std::map<uint16_t, std::vector<RefOrder>> orders;
    std::map<uint16_t, char>                  state;

    void apply(const std::string& m) {
        const uint8_t* p = bytes(m);
        const uint16_t loc = readU16BE(p + 1);
        std::vector<RefOrder>& book = orders[loc];
        switch (p[0]) {
        case ITCH_MT_SYSTEM_EVENT:
            if (loc == 0 && p[11] == static_cast<uint8_t>(ITCH_SE_START_OF_MESSAGES)) {
                orders.clear();
                state.clear();
            } else if (loc != 0 && p[11] == static_cast<uint8_t>(ITCH_SE_RESYNC)) {
                book.clear();
            }
            break;
        case ITCH_MT_TRADING_ACTION: state[loc] = static_cast<char>(p[19]); break;
        case ITCH_MT_ADD_ORDER:
            erase(book, readU64BE(p + 11));
            book.push_back(orderOf(p));
            break;
        case ITCH_MT_ORDER_EXECUTED:
        case ITCH_MT_ORDER_EXECUTED_PX:
        case ITCH_MT_ORDER_CANCEL: {
            RefOrder& o = find(book, readU64BE(p + 11));
            const uint32_t q = readU32BE(p + 19);
            if (q > o.shares) throw std::runtime_error("reduction exceeds displayed shares");
            o.shares -= q;
            break;
        }
        case ITCH_MT_ORDER_DELETE: erase(book, readU64BE(p + 11)); break;
        case ITCH_MT_ORDER_REPLACE: {
            RefOrder o = find(book, readU64BE(p + 11));
            erase(book, o.ref);
            book.push_back({readU64BE(p + 19), o.side, readU32BE(p + 27), readU32BE(p + 31)});
            break;
        }
        default: break;
        }
    }

    // The displayed orders of `loc` in arrival order (zero shares are not displayed).
    std::vector<RefOrder> displayed(uint16_t loc) const {
        std::vector<RefOrder> out;
        const auto it = orders.find(loc);
        if (it == orders.end()) return out;
        for (const RefOrder& o : it->second)
            if (o.shares > 0) out.push_back(o);
        return out;
    }

    static RefOrder& find(std::vector<RefOrder>& book, uint64_t ref) {
        for (RefOrder& o : book)
            if (o.ref == ref) return o;
        throw std::runtime_error("message for an order never added: " + std::to_string(ref));
    }
    static void erase(std::vector<RefOrder>& book, uint64_t ref) {
        for (auto it = book.begin(); it != book.end(); ++it) {
            if (it->ref == ref) {
                book.erase(it);
                return;
            }
        }
    }
};

std::vector<RefOrder> imageOrders(const ItchBookMirror::Image& img, uint16_t loc) {
    std::vector<RefOrder> out;
    for (const auto& li : img.locates) {
        if (li.locate != loc) continue;
        for (const auto& a : li.orders) out.push_back(orderOf(a.data()));
    }
    return out;
}

char imageState(const ItchBookMirror::Image& img, uint16_t loc) {
    for (const auto& li : img.locates)
        if (li.locate == loc && li.state.size() == ITCH_SIZE_TRADING_ACTION) return li.state[19];
    return 0;
}

// Every locate either side knows: same displayed orders in the same order, same state.
void expectSameBooks(const RefBooks& want, const ItchBookMirror::Image& got) {
    std::map<uint16_t, int> locs;
    for (const auto& [loc, book] : want.orders) locs[loc];
    for (const auto& li : got.locates) locs[li.locate];
    for (const auto& [loc, unused] : locs) {
        if (loc == 0) continue;
        EXPECT_EQ(want.displayed(loc), imageOrders(got, loc)) << "locate " << loc;
        const auto st = want.state.find(loc);
        EXPECT_EQ(st == want.state.end() ? 0 : st->second, imageState(got, loc)) << "locate " << loc;
    }
}

// ── A random valid stream, as the feed would send it ────────────────────────
//
// Adds, partial and full executions (a full one followed by its 'D', as
// ItchPublisher does), cancels, deletes, replaces, trading actions, trades and
// now and then a resync (marker, a 'D' per announced order, 'H', the 'A's of a
// book that lost one order). It tracks its own view to stay valid.
class StreamGen {
public:
    StreamGen(uint64_t seed, uint16_t locates) : rng_(seed), locates_(locates) {}

    // The start of day: 'S' 'O', then per locate 'R' and 'H'.
    template <typename Emit>
    void startOfDay(Emit emit) {
        send(emit, sysEvent(0, ITCH_SE_START_OF_MESSAGES));
        for (uint16_t loc = 1; loc <= locates_; ++loc) {
            send(emit, directory(loc));
            send(emit, action(loc, ITCH_TRADING_STATE_TRADING));
        }
    }

    template <typename Emit>
    void step(Emit emit) {
        const auto loc = static_cast<uint16_t>(1 + rng_() % locates_);
        const std::vector<RefOrder> live = view_.displayed(loc);
        const unsigned op = static_cast<unsigned>(rng_() % 100);
        if (live.empty() || op < 40) {
            const Side side = rng_() % 2 ? Side::Buy : Side::Sell;
            send(emit, add(loc, nextRef_++, side, 1 + static_cast<uint32_t>(rng_() % 50),
                           100 + static_cast<uint32_t>(rng_() % 5)));
            return;
        }
        const RefOrder o = live[rng_() % live.size()];
        if (op < 55) {
            const auto q = 1 + static_cast<uint32_t>(rng_() % o.shares);
            send(emit, op % 2 ? executed(loc, o.ref, q) : executedPx(loc, o.ref, q));
            if (q == o.shares) send(emit, del(loc, o.ref));
        } else if (op < 65) {
            send(emit, o.shares > 1 ? cancel(loc, o.ref, 1 + static_cast<uint32_t>(rng_() % (o.shares - 1)))
                                    : del(loc, o.ref));
        } else if (op < 75) {
            send(emit, del(loc, o.ref));
        } else if (op < 83) {
            send(emit, replace(loc, o.ref, nextRef_++, 1 + static_cast<uint32_t>(rng_() % 50),
                               100 + static_cast<uint32_t>(rng_() % 5)));
        } else if (op < 88) {
            const char states[] = {ITCH_TRADING_STATE_TRADING, ITCH_TRADING_STATE_HALTED,
                                   ITCH_TRADING_STATE_QUOTATION_ONLY, ITCH_TRADING_STATE_PAUSED};
            send(emit, action(loc, states[rng_() % 4]));
        } else if (op < 92) {
            send(emit, trade(loc));
        } else if (op < 94) {
            resync(emit, loc);
        } else {
            send(emit, add(loc, nextRef_++, Side::Buy, 1 + static_cast<uint32_t>(rng_() % 50), 102));
        }
    }

    const RefBooks& view() const { return view_; }

private:
    template <typename Emit>
    void resync(Emit emit, uint16_t loc) {
        std::vector<RefOrder> kept = view_.orders[loc];
        send(emit, sysEvent(loc, ITCH_SE_RESYNC));
        for (const RefOrder& o : kept) send(emit, del(loc, o.ref));
        send(emit, action(loc, ITCH_TRADING_STATE_TRADING));
        if (!kept.empty()) kept.erase(kept.begin() + static_cast<long>(rng_() % kept.size()));
        for (const RefOrder& o : kept)
            if (o.shares > 0)
                send(emit, add(loc, o.ref, o.side == 'B' ? Side::Buy : Side::Sell, o.shares, o.price));
    }

    template <typename Emit>
    void send(Emit emit, const std::string& m) {
        view_.apply(m);
        emit(m);
    }

    std::mt19937_64 rng_;
    uint16_t        locates_;
    uint64_t        nextRef_ = 1;
    RefBooks        view_;
};

}  // namespace

// ── Item 1: the mirror ──────────────────────────────────────────────────────

TEST(ItchBookMirrorTest, KeepsTimePriorityThroughEveryMessageType) {
    ItchBookMirror mirror;
    RefBooks ref;
    uint64_t seq = 0;
    std::string lastState2;
    auto send = [&](const std::string& m) {
        mirror.apply(++seq, bytes(m), m.size());
        ref.apply(m);
    };
    send(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    send(directory(1));
    send(action(1, ITCH_TRADING_STATE_TRADING));
    send(add(1, 1, Side::Buy, 10, 100));
    send(add(1, 2, Side::Buy, 20, 100));
    send(add(1, 3, Side::Buy, 30, 100));
    send(add(1, 4, Side::Sell, 5, 105));
    send(executed(1, 1, 4));          // 1 keeps its place with 6
    send(cancel(1, 2, 5));            // 2 keeps its place with 15
    send(replace(1, 1, 11, 6, 100));  // 1 becomes 11, at the back
    send(executed(1, 3, 30));         // 3 fully executed ...
    send(del(1, 3));                  // ... and deleted
    send(executedPx(1, 4, 2));        // 4 keeps 3
    send(trade(1));                   // no book state
    send(directory(2));
    send(action(2, ITCH_TRADING_STATE_TRADING));
    send(add(2, 20, Side::Sell, 7, 200));
    send(add(2, 21, Side::Sell, 8, 200));
    send(sysEvent(2, ITCH_SE_RESYNC));  // locate 2 rebuilt from a snapshot ...
    send(del(2, 20));
    send(del(2, 21));
    lastState2 = action(2, ITCH_TRADING_STATE_HALTED);
    send(lastState2);
    send(add(2, 21, Side::Sell, 8, 200));  // ... whose priority is 21 then 20
    send(add(2, 20, Side::Sell, 7, 200));

    const ItchBookMirror::Image img = mirror.capture();
    EXPECT_EQ(img.nextSeq, seq + 1);
    ASSERT_EQ(img.locates.size(), 2u);
    EXPECT_EQ(img.locates[0].locate, 1);
    EXPECT_EQ(img.locates[0].directory, directory(1));
    EXPECT_EQ(img.locates[1].state, lastState2);
    const std::vector<RefOrder> want1 = {{2, 'B', 15, 100}, {4, 'S', 3, 105}, {11, 'B', 6, 100}};
    const std::vector<RefOrder> want2 = {{21, 'S', 8, 200}, {20, 'S', 7, 200}};
    EXPECT_EQ(imageOrders(img, 1), want1);
    EXPECT_EQ(imageOrders(img, 2), want2);
    expectSameBooks(ref, img);

    // Start of messages: a new engine life, every locate cleared.
    send(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    send(directory(1));
    const ItchBookMirror::Image after = mirror.capture();
    ASSERT_EQ(after.locates.size(), 1u);
    EXPECT_TRUE(after.locates[0].orders.empty());
    EXPECT_EQ(after.nextSeq, seq + 1);
}

TEST(ItchBookMirrorTest, MatchesAFullStreamSubscriberOnARandomStream) {
    ItchBookMirror mirror;
    mirror.reset(1000);  // a resumed sequence
    EXPECT_EQ(mirror.capture().nextSeq, 1000u);
    StreamGen gen(20261207, 3);
    uint64_t seq = 999;
    auto emit = [&](const std::string& m) { mirror.apply(++seq, bytes(m), m.size()); };
    gen.startOfDay(emit);
    for (int i = 1; i <= 20000; ++i) {
        gen.step(emit);
        if (i % 2500 == 0) {
            const ItchBookMirror::Image img = mirror.capture();
            ASSERT_EQ(img.nextSeq, seq + 1);
            expectSameBooks(gen.view(), img);
        }
    }
}
