// ItchVenueFeedTest — the venue-wide ITCH feed: one MoldUDP64 session, one
// sequence space and one packet journal for every book.
//
// Coverage:
//   1. Every book's messages share one contiguous sequence; locate = symbol;
//      start of day is 'S' 'O', then per symbol 'R', 'H' (snapshot state), 'A's.
//   2. Setup on one thread, publishing on another, after an explicit hand-off.
//   3. addBook refuses a duplicate symbol and one a stock locate cannot carry.

#include "ItchProtocol.h"
#include "ItchUdpTransport.h"
#include "ItchVenueFeed.h"
#include "MatchingEngine.h"
#include "WireBytes.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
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

template <typename F>
bool waitFor(F predicate, int deadlineMs = 2000) {
    const auto start = std::chrono::steady_clock::now();
    while (!predicate()) {
        if (std::chrono::steady_clock::now() - start > std::chrono::milliseconds(deadlineMs))
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}

// Every message a loopback subscriber delivered, by sequence number.
struct Received {
    std::mutex                       mu;
    std::map<uint64_t, std::string>  bySeq;

    void attach(ItchUdpSubscriber& sub) {
        sub.mold().setOnMessage([this](uint64_t seq, const uint8_t* d, size_t n) {
            std::lock_guard<std::mutex> lk(mu);
            bySeq.emplace(seq, std::string(reinterpret_cast<const char*>(d), n));
        });
    }
    size_t size() {
        std::lock_guard<std::mutex> lk(mu);
        return bySeq.size();
    }
    std::vector<std::string> inOrder() {
        std::lock_guard<std::mutex> lk(mu);
        std::vector<std::string> out;
        for (const auto& [seq, m] : bySeq) out.push_back(m);
        return out;
    }
};

ItchVenueFeedConfig configFor(uint16_t port) {
    ItchVenueFeedConfig cfg;
    cfg.session  = "VENUE";
    cfg.destIp   = "127.0.0.1";
    cfg.destPort = port;
    return cfg;
}

const uint8_t* bytes(const std::string& m) { return reinterpret_cast<const uint8_t*>(m.data()); }
uint16_t locate(const std::string& m) { return readU16BE(bytes(m) + 1); }
uint64_t ref(const std::string& m) { return readU64BE(bytes(m) + 11); }

}  // namespace

void test_OneSequenceForEveryBook() {
    TEST(OneSequenceForEveryBook) {
        ItchUdpSubscriber sub;
        Received rx;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));

        MatchingEngine engine;
        engine.addSymbol(1);
        engine.addSymbol(2);
        engine.start();

        ItchVenueFeed feed(configFor(sub.boundPort()));
        feed.addBook(*engine.getOrderBook(1));
        feed.addBook(*engine.getOrderBook(2));
        std::string err;
        CHECK(feed.start(err));
        engine.getOrderBook(1)->setEventListener(&feed.listener(1));
        engine.getOrderBook(2)->setEventListener(&feed.listener(2));

        // Hand-built: book 1 starts with order 50 resting; book 2 in PreOpen
        // (the live book is Continuous — 'H' must come from the snapshot).
        BookSnapshotEvent s1;
        s1.symbolId = 1;
        s1.orders   = {{50, Side::Buy, 990, 10}};
        BookSnapshotEvent s2;
        s2.symbolId = 2;
        s2.state    = TradingState::PreOpen;
        CHECK(feed.publishStartOfDay({s1, s2}, err));

        CHECK(engine.submitOrder(1, 100, 1, Side::Buy,  1000, 10, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(2, 200, 1, Side::Sell, 2000,  5, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(1, 101, 2, Side::Sell, 1000,  4, OrderType::Limit).isAccepted());

        CHECK(waitFor([&] { return rx.size() == 9; }));
        CHECK(sub.mold().gapsObserved() == 0);
        CHECK(sub.mold().nextExpectedSequence() == 10);
        const auto m = rx.inOrder();
        CHECK(m[0][0] == ITCH_MT_SYSTEM_EVENT && locate(m[0]) == 0 && m[0][11] == ITCH_SE_START_OF_MESSAGES);
        CHECK(m[1][0] == ITCH_MT_STOCK_DIRECTORY && locate(m[1]) == 1);
        CHECK(m[2][0] == ITCH_MT_TRADING_ACTION && locate(m[2]) == 1 && m[2][19] == ITCH_TRADING_STATE_TRADING);
        CHECK(m[3][0] == ITCH_MT_ADD_ORDER && locate(m[3]) == 1 && ref(m[3]) == 50);
        CHECK(m[4][0] == ITCH_MT_STOCK_DIRECTORY && locate(m[4]) == 2);
        CHECK(m[5][0] == ITCH_MT_TRADING_ACTION && locate(m[5]) == 2 &&
              m[5][19] == ITCH_TRADING_STATE_QUOTATION_ONLY);
        CHECK(m[6][0] == ITCH_MT_ADD_ORDER && locate(m[6]) == 1 && ref(m[6]) == 100);
        CHECK(m[7][0] == ITCH_MT_ADD_ORDER && locate(m[7]) == 2 && ref(m[7]) == 200);
        CHECK(m[8][0] == ITCH_MT_ORDER_EXECUTED && locate(m[8]) == 1 && ref(m[8]) == 100);

        CHECK(feed.messagesSent() == 9);
        CHECK(feed.datagramsSent() == 9);   // one message per datagram
        CHECK(feed.nextSequence() == 10);
        CHECK(feed.resyncs() == 0);

        engine.getOrderBook(1)->setEventListener(nullptr);
        engine.getOrderBook(2)->setEventListener(nullptr);
        feed.stop();
        sub.stop();
    } END
}

// Boot publishes the start of day on main; the gateway's event thread publishes
// from then on. MoldUDP64Publisher asserts one publishing thread (this TU keeps
// asserts on), so this aborts without the hand-off.
void test_PublishThreadHandOff() {
    TEST(PublishThreadHandOff) {
        ItchUdpSubscriber sub;
        Received rx;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));

        MatchingEngine engine;
        engine.addSymbol(3);
        engine.start();

        ItchVenueFeed feed(configFor(sub.boundPort()));
        feed.addBook(*engine.getOrderBook(3));
        std::string err;
        CHECK(feed.start(err));
        BookSnapshotEvent s3;
        s3.symbolId = 3;
        CHECK(feed.publishStartOfDay({s3}, err));
        engine.getOrderBook(3)->setEventListener(&feed.listener(3));
        feed.releasePublishThread();

        std::thread publisher([&] {
            engine.submitOrder(3, 300, 1, Side::Buy, 500, 7, OrderType::Limit);
        });
        publisher.join();

        CHECK(waitFor([&] { return rx.size() == 4; }));   // S O, R, H, A
        CHECK(sub.mold().gapsObserved() == 0);
        engine.getOrderBook(3)->setEventListener(nullptr);
        feed.stop();
        sub.stop();
    } END
}

void test_AddBookRefusesLocateCollisions() {
    TEST(AddBookRefusesLocateCollisions) {
        MatchingEngine engine;
        engine.addSymbol(4);
        engine.addSymbol(65536 + 4);   // the same 16-bit stock locate
        engine.start();

        ItchVenueFeed feed(configFor(9));
        feed.addBook(*engine.getOrderBook(4));
        bool threw = false;
        try { feed.addBook(*engine.getOrderBook(4)); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
        threw = false;
        try { feed.addBook(*engine.getOrderBook(65536 + 4)); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
        threw = false;
        try { feed.listener(5); } catch (const std::out_of_range&) { threw = true; }
        CHECK(threw);
    } END
}

int main() {
    std::cout << "Running ItchVenueFeedTest\n";
    test_OneSequenceForEveryBook();
    test_PublishThreadHandOff();
    test_AddBookRefusesLocateCollisions();
    std::cout << "\n" << tests_passed << " passed, " << tests_failed << " failed\n";
    return tests_failed > 0 ? 1 : 0;
}
