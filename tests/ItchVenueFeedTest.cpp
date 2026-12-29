// ItchVenueFeedTest — the venue-wide ITCH feed: one MoldUDP64 session, one
// sequence space and one packet journal for every book.
//
// Coverage:
//   1. Every book's messages share one contiguous sequence; locate = symbol + 1
//      (locate 0 is ITCH's system-wide locate);
//      start of day is 'S' 'O', then per symbol 'R', 'H' (snapshot state), 'A's.
//   2. Setup on one thread, publishing on another, after an explicit hand-off.
//   3. addBook refuses a duplicate symbol and one a stock locate cannot carry.
//   4. With a seq file, a second feed continues the sequence where the first
//      stopped; a corrupt, unreadable or other-session file refuses start();
//      a high-water that cannot be persisted halts the feed before it sends.
//      The file holds a reservation: one durable write per seqReserveBlock
//      messages, an orderly restart continues exactly, a crash skips at most
//      a block and never reuses a number.
//   4b. A start of day that continues an existing sequence opens every symbol
//      with the resync marker, so a subscriber holding pre-restart state
//      clears it; a re-request for a pre-restart range is answered with
//      end-of-session.
//   5. A subscriber that misses a range gets it back, byte for byte, from the
//      feed's own SoupBinTCP re-request service (loopback by default).
//   6. A start-of-day order ITCH's 32-bit fields cannot carry fails the start
//      of day, naming the order, before anything is published (MD-8).

#include "ItchProtocol.h"
#include "ItchRetransmissionService.h"
#include "ItchUdpTransport.h"
#include "ItchVenueFeed.h"
#include "MatchingEngine.h"
#include "MoldUDP64.h"
#include "SoupBinTCP.h"
#include "TempPath.h"
#include "WireBytes.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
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

// Where a feed whose datagrams nobody reads sends them: inside this lane's
// test-port range (32100-32199), never bound by any test.
constexpr uint16_t kNoListenerPort = 32100;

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

// A UDP socket the test reads itself, so it can drop datagrams.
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

// A SoupBinTCP client of the re-request service, blocking with a timeout.
struct SoupClient {
    int fd = -1;
    explicit SoupClient(uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        timeval tv{2, 0};
        if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0) {
            if (fd >= 0) ::close(fd);
            fd = -1;
        }
    }
    ~SoupClient() { if (fd >= 0) ::close(fd); }
    bool send(const uint8_t* p, size_t n) { return ::send(fd, p, n, 0) == static_cast<ssize_t>(n); }
    bool recvExactly(uint8_t* p, size_t n) {
        for (size_t got = 0; got < n;) {
            const ssize_t r = ::recv(fd, p + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    }
    // One SoupBinTCP packet: type byte then payload; empty on timeout/close.
    std::vector<uint8_t> recvPacket() {
        uint8_t len[2];
        if (!recvExactly(len, 2)) return {};
        std::vector<uint8_t> body(readU16BE(len));
        if (body.empty() || !recvExactly(body.data(), body.size())) return {};
        return body;
    }
};

}  // namespace

void test_OneSequenceForEveryBook() {
    TEST(OneSequenceForEveryBook) {
        Received rx;            // outlives the subscriber's receive thread
        ItchUdpSubscriber sub;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));

        MatchingEngine engine;
        engine.addSymbol(0);
        engine.addSymbol(2);
        engine.start();

        ItchVenueFeed feed(configFor(sub.boundPort()));
        feed.addBook(*engine.getOrderBook(0));
        feed.addBook(*engine.getOrderBook(2));
        std::string err;
        CHECK(feed.start(err));
        engine.getOrderBook(0)->setEventListener(&feed.listener(0));
        engine.getOrderBook(2)->setEventListener(&feed.listener(2));

        // Hand-built: book 0 starts with order 50 resting; book 2 in PreOpen
        // (the live book is Continuous — 'H' must come from the snapshot).
        BookSnapshotEvent s1;
        s1.symbolId = 0;
        s1.orders   = {{50, Side::Buy, 990, 10}};
        BookSnapshotEvent s2;
        s2.symbolId = 2;
        s2.state    = TradingState::PreOpen;
        CHECK(feed.publishStartOfDay({s1, s2}, err));

        CHECK(engine.submitOrder(0, 100, 1, Side::Buy,  1000, 10, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(2, 200, 1, Side::Sell, 2000,  5, OrderType::Limit).isAccepted());
        CHECK(engine.submitOrder(0, 101, 2, Side::Sell, 1000,  4, OrderType::Limit).isAccepted());
        feed.tick();   // what the gateway's event loop does after every pass

        CHECK(waitFor([&] { return rx.size() == 9; }));
        CHECK(sub.mold().gapsObserved() == 0);
        CHECK(sub.mold().nextExpectedSequence() == 10);
        const auto m = rx.inOrder();
        CHECK(m[0][0] == ITCH_MT_SYSTEM_EVENT && locate(m[0]) == 0 && m[0][11] == ITCH_SE_START_OF_MESSAGES);
        // Symbol 0 is locate 1: locate 0 is the venue's.
        CHECK(m[1][0] == ITCH_MT_STOCK_DIRECTORY && locate(m[1]) == 1);
        CHECK(m[2][0] == ITCH_MT_TRADING_ACTION && locate(m[2]) == 1 && m[2][19] == ITCH_TRADING_STATE_TRADING);
        CHECK(m[3][0] == ITCH_MT_ADD_ORDER && locate(m[3]) == 1 && ref(m[3]) == 50);
        CHECK(m[4][0] == ITCH_MT_STOCK_DIRECTORY && locate(m[4]) == 3);
        CHECK(m[5][0] == ITCH_MT_TRADING_ACTION && locate(m[5]) == 3 &&
              m[5][19] == ITCH_TRADING_STATE_QUOTATION_ONLY);
        CHECK(m[6][0] == ITCH_MT_ADD_ORDER && locate(m[6]) == 1 && ref(m[6]) == 100);
        CHECK(m[7][0] == ITCH_MT_ADD_ORDER && locate(m[7]) == 3 && ref(m[7]) == 200);
        CHECK(m[8][0] == ITCH_MT_ORDER_EXECUTED && locate(m[8]) == 1 && ref(m[8]) == 100);

        CHECK(feed.messagesSent() == 9);
        // 'S' 'O' alone, the rest of the start of day, the three events at the tick.
        CHECK(feed.datagramsSent() == 3);
        CHECK(feed.nextSequence() == 10);
        CHECK(feed.resyncs() == 0);

        engine.getOrderBook(0)->setEventListener(nullptr);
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
        Received rx;            // outlives the subscriber's receive thread
        ItchUdpSubscriber sub;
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
            feed.tick();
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
        engine.addSymbol(65535);       // locate 65536 does not fit
        engine.start();

        ItchVenueFeed feed(configFor(kNoListenerPort));
        feed.addBook(*engine.getOrderBook(4));
        bool threw = false;
        try { feed.addBook(*engine.getOrderBook(4)); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
        threw = false;
        try { feed.addBook(*engine.getOrderBook(65536 + 4)); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
        threw = false;
        try { feed.addBook(*engine.getOrderBook(65535)); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
        threw = false;
        try { feed.listener(5); } catch (const std::out_of_range&) { threw = true; }
        CHECK(threw);
    } END
}


void test_SequenceSurvivesRestart() {
    TEST(SequenceSurvivesRestart) {
        Received rx;            // outlives the subscriber's receive thread
        ItchUdpSubscriber sub;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.start();
        OrderBook* book = engine.getOrderBook(1);

        ItchVenueFeedConfig cfg = configFor(sub.boundPort());
        cfg.seqFile = uniqueTempPath("venue_seq");
        std::remove(cfg.seqFile.c_str());
        BookSnapshotEvent s1;
        s1.symbolId = 1;
        std::string err;
        {
            ItchVenueFeed feed(cfg);
            feed.addBook(*book);
            CHECK(feed.start(err));                        // no file: first boot
            CHECK(feed.nextSequence() == 1);
            CHECK(feed.publishStartOfDay({s1}, err));      // 1..3
            book->setEventListener(&feed.listener(1));
            CHECK(engine.submitOrder(1, 10, 1, Side::Buy, 100, 1, OrderType::Limit).isAccepted());
            book->setEventListener(nullptr);
            CHECK(feed.nextSequence() == 5);
        }   // a crash leaves the same file: each number is persisted before it is sent
        {
            ItchVenueFeed feed(cfg);
            feed.addBook(*book);
            CHECK(feed.start(err));
            CHECK(feed.nextSequence() == 5);
            feed.publishSystemEvent(ITCH_SE_START_OF_MARKET);
        }
        CHECK(waitFor([&] { return rx.size() == 5; }));
        CHECK(sub.mold().gapsObserved() == 0);
        CHECK(sub.mold().nextExpectedSequence() == 6);
        sub.stop();
        std::remove(cfg.seqFile.c_str());
    } END
}

void test_BadSeqFileRefusesStart() {
    TEST(BadSeqFileRefusesStart) {
        ItchVenueFeedConfig cfg = configFor(kNoListenerPort);
        cfg.seqFile = uniqueTempPath("venue_seq_bad");
        auto startWith = [&](const std::string& content, std::string& err) {
            std::ofstream(cfg.seqFile, std::ios::binary | std::ios::trunc) << content;
            ItchVenueFeed feed(cfg);
            return feed.start(err);
        };
        std::string err;
        CHECK(startWith("itch-seq v1 session=VENUE next=12\n", err));   // the format
        for (const std::string& bad : {std::string(""), std::string("garbage\n"),
                                      std::string("itch-seq v1 session=VENUE next=12"),
                                      std::string("itch-seq v1 session=VENUE next=1x2\n"),
                                      std::string("itch-seq v1 session=VENUE next=0\n"),
                                      std::string("itch-seq v1 session=VENUE next=99999999999999999999\n")}) {
            err.clear();
            CHECK(!startWith(bad, err));
            CHECK(err.find(cfg.seqFile) != std::string::npos);
        }
        err.clear();
        CHECK(!startWith("itch-seq v1 session=OTHER next=7\n", err));   // another session's
        CHECK(err.find("OTHER") != std::string::npos);
        std::remove(cfg.seqFile.c_str());

        CHECK(::mkdir(cfg.seqFile.c_str(), 0700) == 0);                   // unreadable
        err.clear();
        {
            ItchVenueFeed feed(cfg);
            CHECK(!feed.start(err));
        }
        CHECK(err.find(cfg.seqFile) != std::string::npos);
        ::rmdir(cfg.seqFile.c_str());
    } END
}

void test_UnpersistableSequenceHaltsFeed() {
    TEST(UnpersistableSequenceHaltsFeed) {
        Received rx;            // outlives the subscriber's receive thread
        ItchUdpSubscriber sub;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));
        const std::string dir = uniqueTempPath("venue_seq_dir");
        CHECK(::mkdir(dir.c_str(), 0700) == 0);
        ItchVenueFeedConfig cfg = configFor(sub.boundPort());
        cfg.seqFile = dir + "/seq";
        cfg.seqReserveBlock = 1;   // a durable write per message

        ItchVenueFeed feed(cfg);
        std::string err;
        CHECK(feed.start(err));
        feed.publishSystemEvent(ITCH_SE_START_OF_MESSAGES);   // seq 1
        CHECK(std::remove(cfg.seqFile.c_str()) == 0);
        CHECK(::rmdir(dir.c_str()) == 0);
        feed.publishSystemEvent(ITCH_SE_START_OF_MARKET);     // cannot persist 3
        feed.publishSystemEvent(ITCH_SE_END_OF_MARKET);
        CHECK(feed.halted());
        CHECK(feed.haltReason().find(cfg.seqFile) != std::string::npos);
        CHECK(feed.messagesSent() == 1);
        CHECK(feed.nextSequence() == 2);
        CHECK(waitFor([&] { return rx.size() == 1; }));
        feed.stop();
        sub.stop();
    } END
}

void test_RestartOpensEachSymbolWithResync() {
    TEST(RestartOpensEachSymbolWithResync) {
        Received rx;            // outlives the subscriber's receive thread
        ItchUdpSubscriber sub;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.start();
        OrderBook* book = engine.getOrderBook(1);

        ItchVenueFeedConfig cfg = configFor(sub.boundPort());
        cfg.seqFile = uniqueTempPath("venue_seq_resume");
        std::remove(cfg.seqFile.c_str());
        BookSnapshotEvent s1;
        s1.symbolId = 1;
        s1.orders   = {{50, Side::Buy, 990, 10}};
        std::string err;
        {
            ItchVenueFeed feed(cfg);                 // first boot: plain start of day
            feed.addBook(*book);
            CHECK(feed.start(err));
            CHECK(feed.publishStartOfDay({s1}, err));   // S O, R, H, A = 1..4
        }
        s1.orders.push_back({51, Side::Sell, 1010, 3});
        cfg.retransmit = true;
        ItchVenueFeed feed(cfg);                     // restart: continues at 5
        feed.addBook(*book);
        CHECK(feed.start(err));
        CHECK(feed.publishStartOfDay({s1}, err));    // S O, R, S resync, H, A, A = 5..10
        CHECK(waitFor([&] { return rx.size() == 10; }));
        CHECK(sub.mold().gapsObserved() == 0);
        const auto m = rx.inOrder();
        CHECK(m[1][0] == ITCH_MT_STOCK_DIRECTORY && m[2][0] == ITCH_MT_TRADING_ACTION &&
              m[3][0] == ITCH_MT_ADD_ORDER);         // first boot: no resync marker
        CHECK(m[4][0] == ITCH_MT_SYSTEM_EVENT && m[4][11] == ITCH_SE_START_OF_MESSAGES);
        CHECK(m[5][0] == ITCH_MT_STOCK_DIRECTORY);
        CHECK(m[6][0] == ITCH_MT_SYSTEM_EVENT && m[6][11] == ITCH_SE_RESYNC &&
              locate(m[6]) == locate(m[5]));         // the symbol's resync, not the venue's
        CHECK(m[7][0] == ITCH_MT_TRADING_ACTION);    // nothing was announced: no 'D'
        CHECK(m[8][0] == ITCH_MT_ADD_ORDER && ref(m[8]) == 50);
        CHECK(m[9][0] == ITCH_MT_ADD_ORDER && ref(m[9]) == 51);
        CHECK(feed.resyncs() == 1);

        // The pre-restart numbers are not in this journal: the answer is
        // end-of-session, not silence.
        SoupClient soup(feed.retransmitPort());
        CHECK(soup.fd >= 0);
        uint8_t login[3 + SOUP_SIZE_LOGIN_REQUEST_PAYLOAD];
        soupWriteLoginRequest(login, "SUB", "PASS", "", 0);
        CHECK(soup.send(login, sizeof login));
        CHECK(soup.recvPacket().at(0) == SOUP_PT_LOGIN_ACCEPTED);
        uint8_t inner[ITCH_RETRANSMIT_REQUEST_BYTES];
        buildRetransmitRequest(inner, 1, 4);
        uint8_t req[3 + ITCH_RETRANSMIT_REQUEST_BYTES];
        soupWriteEnvelope(req, SOUP_PT_UNSEQUENCED_DATA, inner, sizeof inner);
        CHECK(soup.send(req, sizeof req));
        CHECK(soup.recvPacket().at(0) == SOUP_PT_END_OF_SESSION);

        feed.stop();
        sub.stop();
        std::remove(cfg.seqFile.c_str());
    } END
}

void test_MissedRangeComesBackOverSoupBin() {
    TEST(MissedRangeComesBackOverSoupBin) {
        RawUdp udp;
        CHECK(udp.port != 0);
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.start();
        OrderBook* book = engine.getOrderBook(1);

        ItchVenueFeedConfig cfg = configFor(udp.port);
        cfg.retransmit = true;                       // ephemeral port, loopback
        ItchVenueFeed feed(cfg);
        feed.addBook(*book);
        std::string err;
        CHECK(feed.start(err));
        CHECK(feed.retransmitPort() != 0);
        BookSnapshotEvent s1;
        s1.symbolId = 1;
        CHECK(feed.publishStartOfDay({s1}, err));    // 1..3
        book->setEventListener(&feed.listener(1));
        for (OrderId id = 1; id <= 3; ++id) {        // 4..6
            CHECK(engine.submitOrder(1, id, 1, Side::Buy, 100 + static_cast<Price>(id), 1,
                                     OrderType::Limit).isAccepted());
            feed.tick();                             // a datagram each
        }
        book->setEventListener(nullptr);

        // 'S' 'O'; 'R' 'H'; then 4, 5 and 6 one per datagram.
        std::vector<std::vector<uint8_t>> packets;
        for (int i = 0; i < 5; ++i) {
            packets.push_back(udp.recv());
            CHECK(packets.back().size() > MOLD_HEADER_BYTES + 2);
        }
        // The subscriber misses seqs 4 and 5.
        MoldUDP64Subscriber sub;
        sub.setExpectedSession("VENUE");
        uint64_t gapFrom = 0, gapTo = 0;
        sub.setOnGapDetected([&](uint64_t from, uint64_t to) { gapFrom = from; gapTo = to; });
        for (int i : {0, 1, 4}) CHECK(sub.feedPacket(packets[i].data(), packets[i].size()));
        CHECK(gapFrom == 4 && gapTo == 6);
        CHECK(sub.nextExpectedSequence() == 4);

        SoupClient soup(feed.retransmitPort());
        CHECK(soup.fd >= 0);
        uint8_t login[3 + SOUP_SIZE_LOGIN_REQUEST_PAYLOAD];
        soupWriteLoginRequest(login, "SUB", "PASS", "", 0);
        CHECK(soup.send(login, sizeof login));
        CHECK(soup.recvPacket().at(0) == SOUP_PT_LOGIN_ACCEPTED);
        uint8_t inner[ITCH_RETRANSMIT_REQUEST_BYTES];
        buildRetransmitRequest(inner, gapFrom, static_cast<uint16_t>(gapTo - gapFrom));
        uint8_t req[3 + ITCH_RETRANSMIT_REQUEST_BYTES];
        soupWriteEnvelope(req, SOUP_PT_UNSEQUENCED_DATA, inner, sizeof inner);
        CHECK(soup.send(req, sizeof req));

        for (uint64_t seq = gapFrom; seq < gapTo; ++seq) {
            const std::vector<uint8_t> got = soup.recvPacket();
            CHECK(!got.empty() && got[0] == SOUP_PT_SEQUENCED_DATA);
            const std::vector<uint8_t> message(got.begin() + 1, got.end());
            const std::vector<uint8_t>& missed = packets[seq - 2];
            CHECK((message == std::vector<uint8_t>(missed.begin() + MOLD_HEADER_BYTES + 2, missed.end())));
            // Applied as the subscriber would: back through its sequencer.
            // Fixed-size header first, message appended: sizing the vector by
            // message.size() trips GCC 13's -Werror=array-bounds (false positive).
            std::vector<uint8_t> pkt(MOLD_HEADER_BYTES + 2);
            moldWriteHeader(pkt.data(), "VENUE", seq, 1);
            writeU16BE(pkt.data() + MOLD_HEADER_BYTES, static_cast<uint16_t>(message.size()));
            pkt.insert(pkt.end(), message.begin(), message.end());
            CHECK(sub.feedPacket(pkt.data(), pkt.size()));
        }
        CHECK(sub.nextExpectedSequence() == 7);
        feed.stop();
    } END
}

void test_BadRetransmitBindRefusesStart() {
    TEST(BadRetransmitBindRefusesStart) {
        ItchVenueFeedConfig cfg = configFor(kNoListenerPort);
        cfg.retransmit = true;
        cfg.retransmitBind = "256.0.0.1";
        ItchVenueFeed feed(cfg);
        std::string err;
        CHECK(!feed.start(err));
        CHECK(err.find("256.0.0.1") != std::string::npos);
    } END
}

void test_StartOfDayRefusesFieldsITCHCannotCarry() {
    TEST(StartOfDayRefusesFieldsITCHCannotCarry) {
        MatchingEngine engine;
        engine.addSymbol(1);
        engine.addSymbol(2);
        engine.start();
        ItchVenueFeed feed(configFor(kNoListenerPort));
        feed.addBook(*engine.getOrderBook(1));
        feed.addBook(*engine.getOrderBook(2));
        std::string err;
        CHECK(feed.start(err));

        BookSnapshotEvent good1;
        good1.symbolId = 1;
        good1.orders   = {{1, Side::Buy, 100, 5}};
        BookSnapshotEvent good2;
        good2.symbolId = 2;
        const std::vector<BookSnapshotEvent::Entry> unwireable = {
            {77, Side::Sell, Price{1} << 32, 5},          // price past 32 bits
            {78, Side::Buy, 100, Quantity{1} << 32},      // shares past 32 bits
            {79, Side::Buy, -1, 5},                       // negative price
        };
        for (const auto& e : unwireable) {
            BookSnapshotEvent bad = good2;
            bad.orders = {{2, Side::Buy, 90, 1}, e};
            err.clear();
            CHECK(!feed.publishStartOfDay({good1, bad}, err));
            CHECK(err.find("order " + std::to_string(e.orderId)) != std::string::npos);
            CHECK(err.find("symbol 2") != std::string::npos);
        }
        CHECK(feed.messagesSent() == 0);   // refused before anything went out
        CHECK(feed.nextSequence() == 1);
        CHECK(feed.publishStartOfDay({good1, good2}, err));
        CHECK(feed.messagesSent() == 1 + 3 + 2);
        feed.stop();
    } END
}

void test_SequenceReservedInBlocks() {
    TEST(SequenceReservedInBlocks) {
        ItchVenueFeedConfig cfg = configFor(kNoListenerPort);
        cfg.seqFile = uniqueTempPath("venue_seq_lease");
        cfg.seqReserveBlock = 1024;
        const std::string crashed = cfg.seqFile + ".crashed";
        std::remove(cfg.seqFile.c_str());
        std::string err;
        {
            ItchVenueFeed feed(cfg);
            CHECK(feed.start(err));
            CHECK(feed.seqPersists() == 1);               // reserves 1..1024
            for (int i = 0; i < 100; ++i) feed.publishSystemEvent(ITCH_SE_START_OF_MARKET);
            CHECK(feed.seqPersists() == 1);
            for (int i = 100; i < 10000; ++i) feed.publishSystemEvent(ITCH_SE_START_OF_MARKET);
            CHECK(feed.nextSequence() == 10001);
            CHECK(feed.seqPersists() == 10);              // start, then at 1025, 2049 .. 9217
            // What a crash now would leave behind.
            std::ifstream in(cfg.seqFile, std::ios::binary);
            std::ofstream(crashed, std::ios::binary | std::ios::trunc) << in.rdbuf();
            feed.stop();
            CHECK(feed.seqPersists() == 11);              // an orderly stop records the exact next
        }
        {
            ItchVenueFeed feed(cfg);                      // orderly restart: no gap
            CHECK(feed.start(err));
            CHECK(feed.nextSequence() == 10001);
        }
        {
            ItchVenueFeedConfig afterCrash = cfg;         // crash restart: past every number
            afterCrash.seqFile = crashed;                 // the reservation covered
            ItchVenueFeed feed(afterCrash);
            CHECK(feed.start(err));
            CHECK(feed.nextSequence() == 9217 + 1024);
        }
        ItchVenueFeedConfig zero = cfg;
        zero.seqReserveBlock = 0;
        ItchVenueFeed refused(zero);
        CHECK(!refused.start(err));
        CHECK(err.find("seqReserveBlock") != std::string::npos);
        std::remove(cfg.seqFile.c_str());
        std::remove(crashed.c_str());
    } END
}

// Rule 13.14: the venue's own 'S' codes follow the books through the day.
void test_TheDaysSystemEvents() {
    TEST(TheDaysSystemEvents) {
        Received rx;
        ItchUdpSubscriber sub;
        rx.attach(sub);
        CHECK(sub.start("127.0.0.1", 0));
        MatchingEngine engine;
        for (SymbolId s : {1, 2}) engine.addSymbol(s);
        engine.start();
        OrderBook& a = *engine.getOrderBook(1);
        OrderBook& b = *engine.getOrderBook(2);
        std::string err;
        // The venue-wide codes, and the 'H's as lower-case letters, in order.
        const auto wire = [&](ItchVenueFeed& feed) {
            feed.tick();   // sends the open datagram
            CHECK(waitFor([&] { return rx.size() == feed.messagesSent(); }));
            std::string out;
            for (const std::string& m : rx.inOrder()) {
                if (m[0] == ITCH_MT_SYSTEM_EVENT && locate(m) == 0) out += m[11];
                if (m[0] == ITCH_MT_TRADING_ACTION) out += static_cast<char>(m[19] | 0x20);
            }
            return out;
        };
        const auto both = [&](TradingState st) { a.setTradingState(st); b.setTradingState(st); };
        const auto attach = [&](ItchVenueFeed& feed) {
            feed.addBook(a);
            feed.addBook(b);
            CHECK(feed.start(err));
            CHECK(feed.publishStartOfDay({a.displayedSnapshot(), b.displayedSnapshot()}, err));
            a.setEventListener(&feed.listener(1));
            b.setEventListener(&feed.listener(2));
        };
        {
            ItchVenueFeed feed(configFor(sub.boundPort()));
            attach(feed);
            std::string want = "Ott";
            CHECK(wire(feed) == want);          // no session has begun: no code
            both(TradingState::VolatilityAuction);
            both(TradingState::Continuous);
            want += "qqtt";
            CHECK(wire(feed) == want);          // nor is a reopening one
            a.beginSession(100);
            b.beginSession(100);
            want += "qSq";                      // the first book begins it
            CHECK(wire(feed) == want);
            b.setTradingState(TradingState::Halted);
            both(TradingState::Continuous);     // b, halted, resumes only to its pre-open
            want += "htQ";                      // a halted book does not hold the open
            CHECK(wire(feed) == want);
            b.setTradingState(TradingState::PreOpen);
            b.setTradingState(TradingState::Continuous);
            both(TradingState::AuctionClose);
            a.setTradingState(TradingState::PostClose);
            want += "qtqqh";
            CHECK(wire(feed) == want);          // one book is still open
            b.setTradingState(TradingState::PostClose);
            want += "hME";
            CHECK(wire(feed) == want);
            a.beginSession(101);
            b.beginSession(101);
            both(TradingState::Continuous);
            want += "qSqtQt";
            CHECK(wire(feed) == want);          // the next day
            a.setTradingState(TradingState::PostClose);
            a.beginSession(102);                // b never closed: still a new day
            want += "hqS";
            CHECK(wire(feed) == want);
            a.setTradingState(TradingState::Continuous);
            CHECK(wire(feed) == want + "tQ");
            a.setEventListener(nullptr);
            b.setEventListener(nullptr);
        }
        // A start says where the day stands, once, after the books.
        const auto startOver = [&] {
            sub.stop();
            {
                std::lock_guard<std::mutex> lk(rx.mu);
                rx.bySeq.clear();
            }
            ItchUdpSubscriber fresh;
            rx.attach(fresh);
            CHECK(fresh.start("127.0.0.1", 0));
            ItchVenueFeed feed(configFor(fresh.boundPort()));
            attach(feed);
            const std::string got = wire(feed);
            a.setEventListener(nullptr);
            b.setEventListener(nullptr);
            return got;
        };
        CHECK(startOver() == "OttQ");
        both(TradingState::Halted);
        CHECK(startOver() == "OhhQ");           // halted, in the market's hours
        both(TradingState::PostClose);
        CHECK(startOver() == "OhhE");
        a.beginSession(103);
        CHECK(startOver() == "OqhS");
    } END
}

int main() {
    std::cout << "Running ItchVenueFeedTest\n";
    test_TheDaysSystemEvents();
    test_OneSequenceForEveryBook();
    test_PublishThreadHandOff();
    test_AddBookRefusesLocateCollisions();
    test_SequenceSurvivesRestart();
    test_BadSeqFileRefusesStart();
    test_UnpersistableSequenceHaltsFeed();
    test_SequenceReservedInBlocks();
    test_RestartOpensEachSymbolWithResync();
    test_MissedRangeComesBackOverSoupBin();
    test_BadRetransmitBindRefusesStart();
    test_StartOfDayRefusesFieldsITCHCannotCarry();
    std::cout << "\n" << tests_passed << " passed, " << tests_failed << " failed\n";
    return tests_failed > 0 ? 1 : 0;
}
