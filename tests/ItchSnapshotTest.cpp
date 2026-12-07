// ItchSnapshotTest — a late joiner can get the book.
//
//   ItchBookMirrorTest: the feed-side mirror, built only from the feed's own
//     messages, holds what a subscriber that saw every message holds, in time
//     priority within each level ('A' joins the back, 'E'/'C'/'X' keep the
//     place, 'U' is a new order at the back, the resync marker and 'S' 'O'
//     clear), and remembers the next sequence after the last message applied.
//   ItchSnapshotServiceTest: a late joiner takes a snapshot over SoupBinTCP
//     while the feed keeps publishing, applies the live stream from the End of
//     Snapshot number, and holds a full-stream subscriber's books; a client
//     that stops reading is dropped while others are served and the publisher
//     never waits; concurrent clients, per-peer connects and login time are
//     bounded; another session is refused.
//
// The reference subscriber here (RefBooks) is ItchBookReplay's rules kept in
// arrival order: a flat vector per locate, linear scans, strict about drift.

#include "ItchBookMirror.h"
#include "ItchProtocol.h"
#include "ItchSnapshotService.h"
#include "SoupBinTCP.h"
#include "SoupBinTcpFramer.h"
#include "WireBytes.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <iostream>
#include <chrono>
#include <cstdint>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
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

// What applying the image's frames gives a subscriber.
RefBooks booksOf(const ItchBookMirror::Image& img) {
    RefBooks b;
    for (const auto& li : img.locates) {
        if (!li.directory.empty()) b.apply(li.directory);
        if (!li.state.empty()) b.apply(li.state);
        for (const auto& a : li.orders) b.apply(std::string(reinterpret_cast<const char*>(a.data()), a.size()));
    }
    return b;
}

// Every locate either side knows: same displayed orders in the same order, same state.
void expectSameBooks(const RefBooks& want, const RefBooks& got) {
    std::map<uint16_t, int> locs;
    for (const auto& [loc, book] : want.orders) locs[loc];
    for (const auto& [loc, book] : got.orders) locs[loc];
    for (const auto& [loc, unused] : locs) {
        if (loc == 0) continue;
        EXPECT_EQ(want.displayed(loc), got.displayed(loc)) << "locate " << loc;
        const auto w = want.state.find(loc);
        const auto g = got.state.find(loc);
        EXPECT_EQ(w == want.state.end() ? 0 : w->second, g == got.state.end() ? 0 : g->second)
            << "locate " << loc;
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

// ── A snapshot client ──────────────────────────────────────────────────────

constexpr int kWaitMs = 10000;

template <typename F>
bool waitUntil(F done, int timeoutMs = kWaitMs) {
    const auto by = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!done()) {
        if (std::chrono::steady_clock::now() > by) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// A TCP connection to 127.0.0.1:`port`; `rcvBuf` > 0 shrinks its receive buffer.
int connectTo(uint16_t port, int rcvBuf = 0) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    const int one = 1;
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    (void)one;
    if (rcvBuf > 0) ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof rcvBuf);
    timeval tv{5, 0};  // a reply that never comes ends the read, not the test
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool sendLogin(int fd, const std::string& session = "") {
    uint8_t b[3 + SOUP_SIZE_LOGIN_REQUEST_PAYLOAD];
    const size_t n = soupWriteLoginRequest(b, "SUB", "PASS", session, 0);
    return ::send(fd, b, n, MSG_NOSIGNAL) == static_cast<ssize_t>(n);
}

struct SnapshotReply {
    uint8_t                  first = 0;      // the first packet's type
    bool                     ended = false;  // End of Session arrived
    std::vector<std::string> messages;       // Sequenced Data payloads, in order
    uint64_t                 endOfSnapshot = 0;
};

// Read packets until End of Session or the connection ends.
SnapshotReply readReply(int fd) {
    SnapshotReply r;
    SoupBinTcpFramer framer;
    framer.setOnPacket([&](const SoupPacket& p) {
        if (r.first == 0) r.first = p.type;
        if (p.type == SOUP_PT_END_OF_SESSION) r.ended = true;
        if (p.type == SOUP_PT_SEQUENCED_DATA)
            r.messages.emplace_back(reinterpret_cast<const char*>(p.payload), p.payloadLen);
    });
    std::vector<char> buf(1 << 16);
    while (!r.ended) {
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        if (n <= 0 || !framer.feed(buf.data(), static_cast<size_t>(n))) break;
    }
    const std::string& g = r.messages.empty() ? std::string() : r.messages.back();
    if (g.size() == ITCH_SIZE_END_OF_SNAPSHOT && g[0] == static_cast<char>(ITCH_MT_END_OF_SNAPSHOT) &&
        g.find_first_not_of("0123456789", 1) == std::string::npos) {
        r.endOfSnapshot = std::stoull(g.substr(1));
    }
    return r;
}

SnapshotReply takeSnapshot(uint16_t port, const std::string& session = "") {
    const int fd = connectTo(port);
    if (fd < 0 || !sendLogin(fd, session)) {
        if (fd >= 0) ::close(fd);
        return {};
    }
    SnapshotReply r = readReply(fd);
    ::close(fd);
    return r;
}

// The snapshot, then the live stream from the End of Snapshot number on
// (`stream[i]` is sequence i + 1): what a late joiner holds.
RefBooks lateJoiner(const SnapshotReply& r, const std::vector<std::string>& stream) {
    RefBooks b;
    for (const std::string& m : r.messages)
        if (m[0] != static_cast<char>(ITCH_MT_END_OF_SNAPSHOT)) b.apply(m);
    for (uint64_t seq = r.endOfSnapshot; seq <= stream.size(); ++seq) b.apply(stream[seq - 1]);
    return b;
}

// 'S' 'O' first, 'G' last, and per locate 'R' then 'H' then its 'A's.
void expectSnapshotShape(const SnapshotReply& r) {
    ASSERT_GE(r.messages.size(), 2u);
    const std::string& first = r.messages.front();
    ASSERT_EQ(first.size(), ITCH_SIZE_SYSTEM_EVENT);
    EXPECT_EQ(first[0], static_cast<char>(ITCH_MT_SYSTEM_EVENT));
    EXPECT_EQ(readU16BE(bytes(first) + 1), 0);
    EXPECT_EQ(first[11], ITCH_SE_START_OF_MESSAGES);
    EXPECT_EQ(r.messages.back()[0], static_cast<char>(ITCH_MT_END_OF_SNAPSHOT));
    uint16_t loc = 0;
    char last = 'S';
    for (size_t i = 1; i + 1 < r.messages.size(); ++i) {
        const std::string& m = r.messages[i];
        const uint16_t at = readU16BE(bytes(m) + 1);
        if (m[0] == static_cast<char>(ITCH_MT_STOCK_DIRECTORY)) {
            EXPECT_GT(at, loc) << "locates ascend";
            loc = at;
        } else {
            EXPECT_EQ(at, loc) << "message " << i << " outside its locate's run";
            EXPECT_TRUE(m[0] == static_cast<char>(ITCH_MT_TRADING_ACTION) ? last == 'R'
                                                                          : m[0] == static_cast<char>(ITCH_MT_ADD_ORDER))
                << "message " << i << " is '" << m[0] << "' after '" << last << "'";
        }
        last = m[0];
    }
}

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
    expectSameBooks(ref, booksOf(img));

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
            expectSameBooks(gen.view(), booksOf(img));
        }
    }
}

// What the mirror costs the publishing thread with 10,000 resting orders: per
// message (apply, lock included) and per snapshot (capture: the copy the
// publisher can wait behind). Printed, not asserted; Release numbers go in
// the lane report.
TEST(ItchBookMirrorTest, CostAtTenThousandOrders) {
    using Clock = std::chrono::steady_clock;
    constexpr uint64_t kBook = 10000;
    constexpr int      kMessages = 200000;
    ItchBookMirror mirror;
    uint64_t seq = 0;
    std::vector<std::string> warm;
    warm.push_back(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    warm.push_back(directory(1));
    warm.push_back(action(1, ITCH_TRADING_STATE_TRADING));
    for (uint64_t r = 1; r <= kBook; ++r) warm.push_back(add(1, r, r % 2 ? Side::Buy : Side::Sell, 100, 100 + r % 20));
    for (const std::string& m : warm) mirror.apply(++seq, bytes(m), m.size());

    // Steady state at 10,000: add the newest, execute part of one, delete the oldest.
    std::vector<std::string> msgs;
    msgs.reserve(kMessages);
    uint64_t oldest = 1;
    uint64_t newest = kBook;
    for (int i = 0; msgs.size() < static_cast<size_t>(kMessages); ++i) {
        ++newest;
        msgs.push_back(add(1, newest, i % 2 ? Side::Buy : Side::Sell, 100, 100 + newest % 20));
        msgs.push_back(executed(1, newest - kBook / 2, 1));
        msgs.push_back(del(1, oldest++));
    }
    const auto t0 = Clock::now();
    for (const std::string& m : msgs) mirror.apply(++seq, bytes(m), m.size());
    const auto t1 = Clock::now();
    const double nsPerMessage =
        std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(msgs.size());

    std::vector<double> captureUs;
    size_t orders = 0;
    for (int i = 0; i < 51; ++i) {
        const auto c0 = Clock::now();
        const ItchBookMirror::Image img = mirror.capture();
        captureUs.push_back(std::chrono::duration<double, std::micro>(Clock::now() - c0).count());
        orders = img.locates.at(0).orders.size();
    }
    std::sort(captureUs.begin(), captureUs.end());
    EXPECT_EQ(orders, kBook);
    std::cout << "[ cost     ] apply " << nsPerMessage << " ns/message; capture of " << orders
              << " orders: median " << captureUs[25] << " us, max " << captureUs.back() << " us\n";
    RecordProperty("apply_ns_per_message", std::to_string(nsPerMessage));
    RecordProperty("capture_us_median", std::to_string(captureUs[25]));
}

// ── Item 2: the snapshot service ────────────────────────────────────────────

TEST(ItchSnapshotServiceTest, LateJoinerMatchesAFullStreamSubscriber) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ASSERT_TRUE(service.start(0));

    std::vector<std::string> stream;  // stream[i] is sequence i + 1
    std::atomic<bool> warm{false};
    std::atomic<bool> snapped{false};
    std::thread publisher([&] {
        StreamGen gen(42, 3);
        auto emit = [&](const std::string& m) {
            stream.push_back(m);
            mirror.apply(stream.size(), bytes(m), m.size());
        };
        gen.startOfDay(emit);
        for (int i = 0; i < 5000; ++i) gen.step(emit);  // the book the joiner finds
        warm.store(true);
        for (int i = 0; i < 2000000 && !snapped.load(); ++i) gen.step(emit);  // publishing meanwhile
        for (int i = 0; i < 5000; ++i) gen.step(emit);  // and after
    });
    ASSERT_TRUE(waitUntil([&] { return warm.load(); }));
    const SnapshotReply r = takeSnapshot(service.boundPort());
    snapped.store(true);
    publisher.join();

    ASSERT_EQ(r.first, SOUP_PT_LOGIN_ACCEPTED);
    ASSERT_TRUE(r.ended);
    expectSnapshotShape(r);
    // Taken mid-stream: after the warm-up, before the last 5000.
    EXPECT_GT(r.endOfSnapshot, 5000u);
    EXPECT_LE(r.endOfSnapshot + 5000, stream.size() + 1);
    RefBooks full;
    for (const std::string& m : stream) full.apply(m);
    expectSameBooks(full, lateJoiner(r, stream));
    EXPECT_TRUE(waitUntil([&] { return service.snapshotsServed() == 1; }));
}

// The cut can fall between an execution to zero and its 'D'.
TEST(ItchSnapshotServiceTest, AnOrderExecutedToZeroIsLeftOutAndItsDeleteIsHarmless) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ASSERT_TRUE(service.start(0));
    std::vector<std::string> stream;
    auto emit = [&](const std::string& m) {
        stream.push_back(m);
        mirror.apply(stream.size(), bytes(m), m.size());
    };
    emit(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    emit(directory(1));
    emit(action(1, ITCH_TRADING_STATE_TRADING));
    emit(add(1, 1, Side::Buy, 10, 100));
    emit(add(1, 2, Side::Buy, 5, 100));
    emit(executed(1, 1, 10));
    const SnapshotReply r = takeSnapshot(service.boundPort());
    emit(del(1, 1));
    emit(add(1, 3, Side::Buy, 7, 100));

    ASSERT_TRUE(r.ended);
    EXPECT_EQ(r.endOfSnapshot, 7u);
    ASSERT_EQ(r.messages.size(), 5u);  // S O, R, H, A 2, G
    EXPECT_EQ(r.messages.back(), "G00000000000000000007");
    RefBooks full;
    for (const std::string& m : stream) full.apply(m);
    const RefBooks late = lateJoiner(r, stream);
    expectSameBooks(full, late);
    EXPECT_EQ(late.displayed(1), (std::vector<RefOrder>{{2, 'B', 5, 100}, {3, 'B', 7, 100}}));
}

TEST(ItchSnapshotServiceTest, AClientThatStopsReadingIsDroppedWhileOthersAreServed) {
    ItchBookMirror mirror;
    uint64_t seq = 0;
    auto emit = [&](const std::string& m) { mirror.apply(++seq, bytes(m), m.size()); };
    emit(sysEvent(0, ITCH_SE_START_OF_MESSAGES));
    emit(directory(1));
    emit(action(1, ITCH_TRADING_STATE_TRADING));
    constexpr uint64_t kOrders = 50000;  // ~2 MB of snapshot: far more than the socket buffers
    for (uint64_t i = 1; i <= kOrders; ++i) emit(add(1, i, Side::Buy, 10, 100 + i % 7));
    ItchSnapshotService service(mirror, "VENUE");
    ItchSnapshotLimits limits;
    limits.sendTimeoutMs = 3000;
    service.setLimits(limits);
    ASSERT_TRUE(service.start(0));

    // Logs in, reads the Login Accepted, then never reads again.
    const int stalled = connectTo(service.boundPort(), 4096);
    ASSERT_GE(stalled, 0);
    ASSERT_TRUE(sendLogin(stalled));
    uint8_t accepted[3 + SOUP_SIZE_LOGIN_ACCEPTED_PAYLOAD];
    ASSERT_EQ(::recv(stalled, accepted, sizeof accepted, MSG_WAITALL), static_cast<ssize_t>(sizeof accepted));
    EXPECT_EQ(accepted[2], SOUP_PT_LOGIN_ACCEPTED);

    // Meanwhile another subscriber gets the whole book and the publisher goes on.
    const SnapshotReply r = takeSnapshot(service.boundPort());
    ASSERT_TRUE(r.ended);
    EXPECT_EQ(r.messages.size(), kOrders + 4);
    for (uint64_t i = 1; i <= 1000; ++i) emit(del(1, i));
    EXPECT_EQ(mirror.nextSequence(), seq + 1);
    EXPECT_EQ(service.clientsDropped(), 0u) << "the stalled client is still within its send time";

    EXPECT_TRUE(waitUntil([&] { return service.clientsDropped() == 1; }));
    EXPECT_TRUE(waitUntil([&] { return service.snapshotsServed() == 1; }));
    ::close(stalled);
}

TEST(ItchSnapshotServiceTest, BoundsClientsPeerConnectRateAndLoginTime) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ItchSnapshotLimits limits;
    limits.maxClients     = 2;
    limits.connectsPerSec = 1;
    limits.connectBurst   = 3;
    limits.loginTimeoutMs = 300;
    service.setLimits(limits);
    ASSERT_TRUE(service.start(0));
    const uint16_t port = service.boundPort();

    const int a = connectTo(port);  // neither logs in
    const int b = connectTo(port);
    ASSERT_TRUE(waitUntil([&] { return service.activeConnections() == 2; }));
    const int c = connectTo(port);  // over maxClients: closed at once
    ASSERT_TRUE(waitUntil([&] { return service.connectionsRejected() == 1; }));
    const int d = connectTo(port);  // the peer's fourth connect in its burst of 3: closed at once
    ASSERT_TRUE(waitUntil([&] { return service.connectionsThrottled() == 1; }));
    char byte;
    EXPECT_EQ(::recv(c, &byte, 1, 0), 0);
    EXPECT_EQ(::recv(d, &byte, 1, 0), 0);

    // No Login Request within loginTimeoutMs: dropped, the slots come back.
    EXPECT_TRUE(waitUntil([&] { return service.clientsDropped() == 2; }));
    EXPECT_TRUE(waitUntil([&] { return service.activeConnections() == 0; }));
    EXPECT_EQ(::recv(a, &byte, 1, 0), 0);
    for (const int fd : {a, b, c, d}) ::close(fd);
}

TEST(ItchSnapshotServiceTest, RefusesAnotherSession) {
    ItchBookMirror mirror;
    ItchSnapshotService service(mirror, "VENUE");
    ASSERT_TRUE(service.start(0));
    const SnapshotReply r = takeSnapshot(service.boundPort(), "OTHER");
    EXPECT_EQ(r.first, SOUP_PT_LOGIN_REJECTED);
    EXPECT_TRUE(r.messages.empty());
    EXPECT_EQ(service.snapshotsServed(), 0u);
}
