#pragma once
//
// ItchSnapshotSupport — ItchSnapshotTest's helpers: hand-built ITCH frames, a
// reference subscriber that keeps arrival order (RefBooks), a random valid
// stream as the feed would send it (StreamGen), and a SoupBinTCP snapshot
// client. Included by ItchSnapshotTest.cpp only.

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
#include <chrono>
#include <cstdint>
#include <map>
#include <ostream>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace OrderMatcher {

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
// (`stream[i]` is sequence first + i): what a late joiner holds.
RefBooks lateJoiner(const SnapshotReply& r, const std::vector<std::string>& stream, uint64_t first = 1) {
    RefBooks b;
    for (const std::string& m : r.messages)
        if (m[0] != static_cast<char>(ITCH_MT_END_OF_SNAPSHOT)) b.apply(m);
    for (uint64_t seq = std::max(r.endOfSnapshot, first); seq < first + stream.size(); ++seq)
        b.apply(stream[seq - first]);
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

}  // namespace OrderMatcher
