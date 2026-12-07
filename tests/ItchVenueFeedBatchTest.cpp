// ItchVenueFeedBatchTest — the venue feed fills its datagrams.
//
// Coverage:
//   1. A burst of small messages leaves in fewer datagrams than messages, every
//      datagram within the MTU, numbered contiguously, journaled under the
//      number it carries, all of it on the wire after one tick(), and a
//      subscriber rebuilds the same books.
//   2. A system event goes out at once with what was pending before it; stop()
//      sends what is pending, so 'C' stays the last message.
//   3. A reservation that cannot be made durable sends what is pending (every
//      number of it is covered) and halts before the first number it does not
//      cover.
//   4. A subscriber that loses the last datagram before a quiet spell learns
//      of the gap from the heartbeat the next idle tick sends, and recovers
//      it; stop() ends with End of Session after 'C'; a halted feed sends
//      neither.
//   5. Measurement (printed): messages per datagram, datagrams, and the
//      publishing thread's time per message for one burst of orders and fills.

#include "ItchBookReplay.h"
#include "ItchProtocol.h"
#include "ItchVenueFeed.h"
#include "MatchingEngine.h"
#include "MoldUDP64.h"
#include "TempPath.h"
#include "WireBytes.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <thread>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace OrderMatcher;

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                        \
    std::cout << "  " << #name << "... " << std::flush;                   \
    try
#define END                                                               \
    catch (const std::exception& e) {                                     \
        std::cout << "FAIL: " << e.what() << "\n";                        \
        ++tests_failed;                                                   \
        return;                                                           \
    }                                                                     \
    std::cout << "ok\n";                                                  \
    ++tests_passed;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            throw std::runtime_error("CHECK failed: " #cond);             \
        }                                                                 \
    } while (0)

namespace {

// Where a feed whose datagrams nobody reads sends them (this lane's range).
constexpr uint16_t kNoListenerPort = 32501;

// A loopback UDP socket the test reads itself.
struct RawUdp {
    int      fd = -1;
    uint16_t port = 0;
    RawUdp() {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            return;
        }
        port = ntohs(a.sin_port);
        int rcvbuf = 8 << 20;   // a whole burst sits here until the test reads it
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
        timeval tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    ~RawUdp() { if (fd >= 0) ::close(fd); }
    std::vector<uint8_t> recv() {
        std::vector<uint8_t> buf(64 * 1024);
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        buf.resize(n > 0 ? static_cast<size_t>(n) : 0);
        return buf;
    }
};

ItchVenueFeedConfig configFor(uint16_t port) {
    ItchVenueFeedConfig cfg;
    cfg.session  = "VENUE";
    cfg.destIp   = "127.0.0.1";
    cfg.destPort = port;
    return cfg;
}

// What a subscriber holds: every message by number, and a book per locate.
struct Subscriber {
    MoldUDP64Subscriber                         mold;
    std::map<uint64_t, std::vector<uint8_t>>    bySeq;
    std::map<uint16_t, testing::ItchBookReplay> books;
    size_t                                      datagrams = 0;
    Subscriber() {
        mold.setExpectedSession("VENUE");
        mold.setOnMessage([this](uint64_t seq, const uint8_t* d, size_t n) {
            bySeq.emplace(seq, std::vector<uint8_t>(d, d + n));
            books[readU16BE(d + 1)].applyMessage(d);
        });
    }
    // Reads `count` datagrams; each must be within the MTU and well formed.
    void read(RawUdp& udp, uint64_t count) {
        for (uint64_t i = 0; i < count; ++i) {
            const std::vector<uint8_t> pkt = udp.recv();
            CHECK(!pkt.empty() && pkt.size() <= MOLD_DEFAULT_MTU);
            CHECK(mold.feedPacket(pkt.data(), pkt.size()));
            ++datagrams;
        }
    }
};

std::map<Price, Quantity> depthOf(const BookSnapshotEvent& s, Side side) {
    std::map<Price, Quantity> levels;
    for (const auto& o : s.orders) {
        if (o.side == side && o.displayed > 0) levels[o.price] += o.displayed;
    }
    return levels;
}

// A burst of orders and fills across `symbols` books: resting orders on both
// sides around 1000, a third of them marketable.
void burst(MatchingEngine& engine, int symbols, int orders, uint32_t seed) {
    std::mt19937 rng(seed);
    for (int i = 0; i < orders; ++i) {
        const auto sym = static_cast<SymbolId>(rng() % static_cast<uint32_t>(symbols));
        const Side side = rng() % 2 ? Side::Buy : Side::Sell;
        const bool cross = rng() % 3 == 0;
        const Price px = side == Side::Buy ? (cross ? 1005 : 990 + Price(rng() % 10))
                                           : (cross ? 995 : 1001 + Price(rng() % 10));
        engine.submitOrder(sym, static_cast<OrderId>(i + 1), static_cast<ParticipantId>(1 + i % 1000),
                           side, px, 1 + Quantity(rng() % 20), OrderType::Limit);
    }
}

}  // namespace

void test_BurstFillsDatagrams() {
    TEST(BurstFillsDatagrams) {
        RawUdp udp;
        CHECK(udp.port != 0);
        constexpr int kSymbols = 3;
        MatchingEngine engine;
        for (int s = 0; s < kSymbols; ++s) engine.addSymbol(static_cast<SymbolId>(s));
        engine.start();
        ItchVenueFeed feed(configFor(udp.port));
        std::vector<BookSnapshotEvent> sod;
        for (int s = 0; s < kSymbols; ++s) {
            feed.addBook(*engine.getOrderBook(static_cast<SymbolId>(s)));
            BookSnapshotEvent e;
            e.symbolId = static_cast<SymbolId>(s);
            sod.push_back(e);
        }
        std::string err;
        CHECK(feed.start(err));
        CHECK(feed.publishStartOfDay(sod, err));
        for (int s = 0; s < kSymbols; ++s)
            engine.getOrderBook(static_cast<SymbolId>(s))->setEventListener(
                &feed.listener(static_cast<SymbolId>(s)));
        burst(engine, kSymbols, 300, 7);
        feed.tick();
        for (int s = 0; s < kSymbols; ++s)
            engine.getOrderBook(static_cast<SymbolId>(s))->setEventListener(nullptr);

        const uint64_t messages = feed.messagesSent();
        CHECK(messages == feed.nextSequence() - 1);
        CHECK(feed.datagramsSent() < messages / 10);   // ~40 small messages per datagram

        Subscriber sub;
        sub.read(udp, feed.datagramsSent());
        CHECK(sub.mold.gapsObserved() == 0);
        CHECK(sub.mold.nextExpectedSequence() == feed.nextSequence());   // nothing held back
        size_t same = 0;
        feed.journal().replayRange(1, 0, [&](uint64_t seq, const uint8_t* d, size_t n) {
            if (sub.bySeq.at(seq) == std::vector<uint8_t>(d, d + n)) ++same;
        });
        CHECK(same == messages);
        for (int s = 0; s < kSymbols; ++s) {
            const BookSnapshotEvent book =
                engine.getOrderBook(static_cast<SymbolId>(s))->displayedSnapshot();
            const testing::ItchBookReplay& replay = sub.books[static_cast<uint16_t>(s + 1)];
            CHECK(replay.depth(Side::Buy) == depthOf(book, Side::Buy));
            CHECK(replay.depth(Side::Sell) == depthOf(book, Side::Sell));
            CHECK(!book.orders.empty());
        }
        feed.stop();
    } END
}

void test_SystemEventAndStopSendWhatIsPending() {
    TEST(SystemEventAndStopSendWhatIsPending) {
        RawUdp udp;
        MatchingEngine engine;
        engine.addSymbol(0);
        engine.start();
        ItchVenueFeed feed(configFor(udp.port));
        feed.addBook(*engine.getOrderBook(0));
        std::string err;
        CHECK(feed.start(err));
        BookSnapshotEvent s0;
        s0.symbolId = 0;
        CHECK(feed.publishStartOfDay({s0}, err));          // 1..3, on the wire
        const uint64_t afterStartOfDay = feed.datagramsSent();
        engine.getOrderBook(0)->setEventListener(&feed.listener(0));
        CHECK(engine.submitOrder(0, 1, 1, Side::Buy, 100, 5, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(0, 2, 2, Side::Buy, 101, 5, OrderType::Limit).isAccepted());
        CHECK(feed.datagramsSent() == afterStartOfDay);     // 4, 5 pending
        CHECK(feed.nextSequence() == 6);                    // pending messages are numbered
        feed.publishSystemEvent(ITCH_SE_END_OF_MARKET);     // 6, sent with 4 and 5
        CHECK(feed.datagramsSent() == afterStartOfDay + 1);
        CHECK(engine.submitOrder(0, 3, 3, Side::Buy, 102, 5, OrderType::Limit).isAccepted());
        engine.getOrderBook(0)->setEventListener(nullptr);
        feed.publishSystemEvent(ITCH_SE_END_OF_MESSAGES);   // 7 'A', 8 'C'
        feed.stop();

        Subscriber sub;
        sub.read(udp, afterStartOfDay + 2);
        CHECK(sub.mold.nextExpectedSequence() == 9);
        const std::vector<uint8_t>& last = sub.bySeq.rbegin()->second;
        CHECK(last[0] == ITCH_MT_SYSTEM_EVENT && last[11] == ITCH_SE_END_OF_MESSAGES);
        CHECK(sub.bySeq.at(6)[11] == ITCH_SE_END_OF_MARKET);
        // Then End of Session, carrying the next number.
        const std::vector<uint8_t> eos = udp.recv();
        MoldHeader h{};
        CHECK(moldReadHeader(eos.data(), eos.size(), h));
        CHECK(h.messageCount == MOLD_END_OF_SESSION && h.sequenceNumber == 9);
    } END
}

void test_HeartbeatRevealsALostLastDatagram() {
    TEST(HeartbeatRevealsALostLastDatagram) {
        constexpr uint64_t kSecond = 1'000'000'000;
        RawUdp udp;
        MatchingEngine engine;
        engine.addSymbol(0);
        engine.start();
        ItchVenueFeedConfig cfg = configFor(udp.port);
        cfg.heartbeatIntervalNs = kSecond;
        cfg.moldRequest = true;
        ItchVenueFeed feed(cfg);
        feed.addBook(*engine.getOrderBook(0));
        std::string err;
        CHECK(feed.start(err));
        BookSnapshotEvent s0;
        s0.symbolId = 0;
        CHECK(feed.publishStartOfDay({s0}, err));           // 1..3
        uint64_t now = 5 * kSecond;                         // the test's clock
        feed.tick(now);
        engine.getOrderBook(0)->setEventListener(&feed.listener(0));
        CHECK(engine.submitOrder(0, 1, 1, Side::Buy, 100, 5, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(0, 2, 2, Side::Buy, 101, 5, OrderType::Limit).isAccepted());
        engine.getOrderBook(0)->setEventListener(nullptr);
        feed.tick(now += 1000);                             // 4, 5: the last data before a lull
        const uint64_t dataDatagrams = feed.datagramsSent();
        feed.tick(now += kSecond / 2);                      // quiet, but not for long enough
        feed.tick(now += kSecond / 2 - 1);
        CHECK(feed.heartbeatsSent() == 0);
        feed.tick(now += 1);                                // a second since the last datagram
        CHECK(feed.heartbeatsSent() == 1);
        feed.tick(now += kSecond - 1);
        CHECK(feed.heartbeatsSent() == 1);                  // a heartbeat restarts the interval
        feed.tick(now += 1);
        CHECK(feed.heartbeatsSent() == 2);
        CHECK(feed.datagramsSent() == dataDatagrams + 2);

        // The subscriber loses the datagram carrying 4 and 5; the heartbeat
        // says the next number is 6, so it knows, and re-requests.
        Subscriber sub;
        std::vector<std::pair<uint64_t, uint64_t>> gaps;
        sub.mold.setOnGapDetected([&](uint64_t from, uint64_t to) { gaps.emplace_back(from, to); });
        for (uint64_t i = 0; i < dataDatagrams + 1; ++i) {
            const std::vector<uint8_t> pkt = udp.recv();
            MoldHeader h{};
            CHECK(moldReadHeader(pkt.data(), pkt.size(), h));
            if (h.sequenceNumber == 4 && h.messageCount == 2) continue;   // lost
            CHECK(sub.mold.feedPacket(pkt.data(), pkt.size()));
        }
        CHECK(sub.mold.heartbeatsReceived() == 1);
        CHECK((gaps == std::vector<std::pair<uint64_t, uint64_t>>{{4, 6}}));

        RawUdp requester;
        uint8_t req[MOLD_HEADER_BYTES];
        moldWriteHeader(req, "VENUE", 4, 2);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(feed.moldRequestServer()->boundPort());
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(::sendto(requester.fd, req, sizeof req, 0, reinterpret_cast<sockaddr*>(&to),
                       sizeof to) == static_cast<ssize_t>(sizeof req));
        const std::vector<uint8_t> answer = requester.recv();
        CHECK(sub.mold.feedPacket(answer.data(), answer.size()));
        CHECK(sub.mold.nextExpectedSequence() == 6);
        CHECK(sub.books[1].liveCount() == 2);
        feed.stop();
    } END
}

void test_HaltSendsWhatIsCoveredAndNothingElse() {
    TEST(HaltSendsWhatIsCoveredAndNothingElse) {
        RawUdp udp;
        const std::string dir = uniqueTempPath("wire_seq_dir");
        CHECK(::mkdir(dir.c_str(), 0700) == 0);
        MatchingEngine engine;
        engine.addSymbol(0);
        engine.start();
        ItchVenueFeedConfig cfg = configFor(udp.port);
        cfg.seqFile = dir + "/seq";
        cfg.seqReserveBlock = 8;                            // start() reserves 1..8
        ItchVenueFeed feed(cfg);
        feed.addBook(*engine.getOrderBook(0));
        std::string err;
        CHECK(feed.start(err));
        BookSnapshotEvent s0;
        s0.symbolId = 0;
        CHECK(feed.publishStartOfDay({s0}, err));           // 1..3
        CHECK(std::remove(cfg.seqFile.c_str()) == 0);
        CHECK(::rmdir(dir.c_str()) == 0);                   // 9 cannot be reserved
        engine.getOrderBook(0)->setEventListener(&feed.listener(0));
        for (OrderId id = 1; id <= 10; ++id) {
            engine.submitOrder(0, id, id, Side::Buy, 100 + Price(id), 1, OrderType::Limit);
        }
        engine.getOrderBook(0)->setEventListener(nullptr);
        CHECK(feed.halted());
        CHECK(feed.messagesSent() == 8);
        CHECK(feed.nextSequence() == 9);
        feed.tick(1);
        feed.tick(1 + 10'000'000'000ULL);                   // halted: no heartbeat
        feed.stop();                                        // and no End of Session

        Subscriber sub;
        sub.read(udp, feed.datagramsSent());
        CHECK(sub.mold.nextExpectedSequence() == 9);        // 4..8 went out, 9.. never
        CHECK(sub.bySeq.size() == 8);
        CHECK(udp.recv().empty());
    } END
}

// Not a pass/fail check: the numbers the report quotes. The same seeded burst
// through an engine with the feed attached and one without; the difference is
// the publishing thread's cost of the feed.
void measure() {
    constexpr int kSymbols = 4;
    constexpr int kOrders  = 20000;
    // `flood`: a thread sends MoldUDP64 requests for 256 messages as fast as
    // it can to the feed's request server for the whole burst.
    auto run = [&](bool withFeed, uint64_t& messages, uint64_t& datagrams, bool flood = false) {
        MatchingEngine engine;
        for (int s = 0; s < kSymbols; ++s) engine.addSymbol(static_cast<SymbolId>(s));
        engine.start();
        ItchVenueFeedConfig cfg = configFor(kNoListenerPort);
        cfg.moldRequest = flood;
        ItchVenueFeed feed(cfg);
        std::vector<BookSnapshotEvent> sod;
        for (int s = 0; s < kSymbols; ++s) {
            feed.addBook(*engine.getOrderBook(static_cast<SymbolId>(s)));
            BookSnapshotEvent e;
            e.symbolId = static_cast<SymbolId>(s);
            sod.push_back(e);
        }
        std::string err;
        if (!feed.start(err) || !feed.publishStartOfDay(sod, err)) throw std::runtime_error(err);
        if (withFeed) {
            for (int s = 0; s < kSymbols; ++s)
                engine.getOrderBook(static_cast<SymbolId>(s))->setEventListener(
                    &feed.listener(static_cast<SymbolId>(s)));
        }
        std::atomic<bool> flooding{flood};
        uint64_t floodRequests = 0;
        std::thread flooder([&] {
            if (!flood) return;
            RawUdp src;
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(feed.moldRequestServer()->boundPort());
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            uint8_t req[MOLD_HEADER_BYTES];
            moldWriteHeader(req, "VENUE", 1, 256);
            while (flooding.load()) {
                if (::sendto(src.fd, req, sizeof req, 0, reinterpret_cast<sockaddr*>(&to),
                             sizeof to) == static_cast<ssize_t>(sizeof req)) {
                    ++floodRequests;
                }
            }
        });
        const uint64_t m0 = feed.messagesSent(), d0 = feed.datagramsSent();
        const auto t0 = std::chrono::steady_clock::now();
        burst(engine, kSymbols, kOrders, 11);
        feed.tick();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - t0).count();
        flooding.store(false);
        flooder.join();
        if (flood) {
            const MoldRequestServer& srv = *feed.moldRequestServer();
            std::printf("  [measure] flood: %llu requests sent, %llu answered, %llu throttled\n",
                        static_cast<unsigned long long>(floodRequests),
                        static_cast<unsigned long long>(srv.requestsServed()),
                        static_cast<unsigned long long>(srv.requestsThrottled()));
        }
        messages  = feed.messagesSent() - m0;
        datagrams = feed.datagramsSent() - d0;
        for (int s = 0; s < kSymbols; ++s)
            engine.getOrderBook(static_cast<SymbolId>(s))->setEventListener(nullptr);
        return static_cast<double>(ns);
    };
    uint64_t messages = 0, datagrams = 0, unused = 0;
    double withNs = 0, withoutNs = 0, floodNs = 0;
    for (int rep = 0; rep < 3; ++rep) {   // best of three, each way
        const double w = run(true, messages, datagrams);
        const double wo = run(false, unused, unused);
        const double f = run(true, unused, unused, true);
        withNs    = rep == 0 ? w : std::min(withNs, w);
        withoutNs = rep == 0 ? wo : std::min(withoutNs, wo);
        floodNs   = rep == 0 ? f : std::min(floodNs, f);
    }
    std::printf("  [measure] under a request flood: %.0f ns/message (%.0f ns/order)\n",
                messages ? (floodNs - withoutNs) / static_cast<double>(messages) : 0.0,
                floodNs / kOrders);
    std::printf("  [measure] %d orders, %d symbols: %llu messages in %llu datagrams "
                "(%.1f per datagram); feed cost on the publishing thread %.0f ns/message "
                "(%.0f ns/order with the feed, %.0f without)\n",
                kOrders, kSymbols, static_cast<unsigned long long>(messages),
                static_cast<unsigned long long>(datagrams),
                datagrams ? static_cast<double>(messages) / static_cast<double>(datagrams) : 0.0,
                messages ? (withNs - withoutNs) / static_cast<double>(messages) : 0.0,
                withNs / kOrders, withoutNs / kOrders);
}

int main() {
    std::cout << "ItchVenueFeedBatchTest\n";
    test_BurstFillsDatagrams();
    test_SystemEventAndStopSendWhatIsPending();
    test_HaltSendsWhatIsCoveredAndNothingElse();
    test_HeartbeatRevealsALostLastDatagram();
    measure();
    std::cout << tests_passed << " passed, " << tests_failed << " failed\n";
    return tests_failed == 0 ? 0 : 1;
}
