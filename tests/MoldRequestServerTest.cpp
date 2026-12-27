// MoldRequestServerTest — the standard MoldUDP64 re-request, over UDP.
//
// Coverage:
//   1. A subscriber that drops datagrams on purpose recovers them from the
//      feed's re-request server using only the MoldUDP64 wire format: a
//      20-byte request out, ordinary downstream packets back (no SoupBinTCP).
//   2. A short or long packet, another session or a count of 0 is ignored and
//      counted, never answered.
//   3. One request is answered with at most maxReplay messages, packed into
//      datagrams no larger than the MTU.
//   4. Numbers the journal does not hold are not answered; a hole in the
//      journal starts a new packet at the next number held.
//   5. A budget of datagrams per source and one for the whole server drop
//      requests over them; the refill takes its clock as an argument. Forged
//      sources cannot grow the table past its bound or win a spent source a
//      new budget, and by default a whole 65536-message window comes back in
//      seconds.
//   6. Port 0 is read back; a bind address that does not parse refuses start,
//      for the server and for the feed that runs it.

#include "ItchVenueFeed.h"
#include "MatchingEngine.h"
#include "MoldPacketJournal.h"
#include "MoldRequestServer.h"
#include "MoldUDP64.h"
#include "WireBytes.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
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

// A loopback UDP socket on an ephemeral port; receives with a timeout and
// sends to a loopback port.
struct Udp {
    int      fd = -1;
    uint16_t port = 0;
    explicit Udp(int timeoutMs = 2000) {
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
        timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    ~Udp() { if (fd >= 0) ::close(fd); }
    std::vector<uint8_t> recv() {
        std::vector<uint8_t> buf(64 * 1024);
        const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
        buf.resize(n > 0 ? static_cast<size_t>(n) : 0);
        return buf;
    }
    bool sendTo(uint16_t to, const uint8_t* p, size_t n) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(to);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return ::sendto(fd, p, n, 0, reinterpret_cast<sockaddr*>(&a), sizeof a) ==
               static_cast<ssize_t>(n);
    }
    // A MoldUDP64 request: the downstream header's 20 bytes.
    bool request(uint16_t to, const char* session, uint64_t seq, uint16_t count) {
        uint8_t req[MOLD_HEADER_BYTES];
        moldWriteHeader(req, session, seq, count);
        return sendTo(to, req, sizeof req);
    }
};

MoldHeader headerOf(const std::vector<uint8_t>& pkt) {
    MoldHeader h{};
    if (!moldReadHeader(pkt.data(), pkt.size(), h)) throw std::runtime_error("short packet");
    return h;
}

// A journal holding `seqs`, each message 30 bytes tagged with its number.
void fill(MoldPacketJournal& j, uint64_t from, uint64_t to) {
    for (uint64_t s = from; s <= to; ++s) {
        uint8_t msg[30] = {};
        writeU64BE(msg, s);
        j.record(s, msg, sizeof msg);
    }
}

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

}  // namespace

void test_DroppedDatagramsComeBackOverMoldUdp() {
    TEST(DroppedDatagramsComeBackOverMoldUdp) {
        Udp live;                                // the multicast group, as a socket
        CHECK(live.port != 0);
        MatchingEngine engine;
        engine.addSymbol(0);
        engine.addSymbol(1);
        engine.start();

        ItchVenueFeedConfig cfg;
        cfg.session     = "VENUE";
        cfg.destIp      = "127.0.0.1";
        cfg.destPort    = live.port;
        cfg.moldRequest = true;                  // UDP re-request only, no SoupBinTCP
        ItchVenueFeed feed(cfg);
        feed.addBook(*engine.getOrderBook(0));
        feed.addBook(*engine.getOrderBook(1));
        std::string err;
        CHECK(feed.start(err));
        CHECK(feed.retransmitPort() == 0);
        CHECK(feed.moldRequestServer() && feed.moldRequestServer()->boundPort() != 0);
        BookSnapshotEvent s0, s1;
        s0.symbolId = 0;
        s1.symbolId = 1;
        CHECK(feed.publishStartOfDay({s0, s1}, err));
        engine.getOrderBook(0)->setEventListener(&feed.listener(0));
        engine.getOrderBook(1)->setEventListener(&feed.listener(1));
        for (OrderId id = 1; id <= 40; ++id) {
            const SymbolId sym = static_cast<SymbolId>(id % 2);
            const Side side = id % 3 == 0 ? Side::Sell : Side::Buy;
            CHECK(engine.submitOrder(sym, id, static_cast<ParticipantId>(id), side, 100, 5, OrderType::Limit).isAccepted());
            if (id % 5 == 0) feed.tick();        // a datagram per few events
        }
        engine.getOrderBook(0)->setEventListener(nullptr);
        engine.getOrderBook(1)->setEventListener(nullptr);
        const uint64_t last = feed.nextSequence() - 1;
        CHECK(last > 40);

        // Lose every third datagram, but not the last: a lost last datagram
        // shows only on a heartbeat (ItchVenueFeedBatchTest).
        MoldUDP64Subscriber sub;
        sub.setExpectedSession("VENUE");
        std::map<uint64_t, std::vector<uint8_t>> got;
        std::vector<std::pair<uint64_t, uint64_t>> gaps;
        sub.setOnMessage([&](uint64_t seq, const uint8_t* d, size_t n) {
            got.emplace(seq, std::vector<uint8_t>(d, d + n));
        });
        sub.setOnGapDetected([&](uint64_t from, uint64_t to) { gaps.emplace_back(from, to); });
        const uint64_t datagrams = feed.datagramsSent();
        for (uint64_t i = 0; i < datagrams; ++i) {
            const std::vector<uint8_t> pkt = live.recv();
            CHECK(!pkt.empty());
            if (i % 3 == 1 && i + 1 < datagrams) continue;
            CHECK(sub.feedPacket(pkt.data(), pkt.size()));
        }
        CHECK(!gaps.empty());
        CHECK(sub.nextExpectedSequence() < last);

        // Recover each gap with a 20-byte MoldUDP64 request; the answers are
        // downstream packets fed through the same subscriber.
        Udp requester;
        const uint16_t server = feed.moldRequestServer()->boundPort();
        for (const auto& [from, to] : gaps) {
            CHECK(requester.request(server, "VENUE", from, static_cast<uint16_t>(to - from)));
            while (sub.nextExpectedSequence() < to) {
                const std::vector<uint8_t> pkt = requester.recv();
                CHECK(!pkt.empty() && pkt.size() <= MOLD_DEFAULT_MTU);
                CHECK(headerOf(pkt).session == "VENUE");
                CHECK(sub.feedPacket(pkt.data(), pkt.size()));
            }
        }
        CHECK(sub.nextExpectedSequence() == last + 1);
        CHECK(got.size() == last);
        // Byte for byte what the feed published.
        size_t compared = 0;
        feed.journal().replayRange(1, 0, [&](uint64_t seq, const uint8_t* d, size_t n) {
            if (got.at(seq) == std::vector<uint8_t>(d, d + n)) ++compared;
        });
        CHECK(compared == last);
        CHECK(feed.moldRequestServer()->requestsServed() == gaps.size());
        feed.stop();
    } END
}

void test_MalformedRequestsAreIgnored() {
    TEST(MalformedRequestsAreIgnored) {
        MoldPacketJournal journal(100);
        fill(journal, 1, 10);
        MoldRequestServer server(journal, "VENUE");
        CHECK(server.start());
        Udp client;
        uint8_t req[MOLD_HEADER_BYTES + 1] = {};
        moldWriteHeader(req, "VENUE", 1, 1);
        CHECK(client.sendTo(server.boundPort(), req, MOLD_HEADER_BYTES - 1));   // short
        CHECK(client.sendTo(server.boundPort(), req, MOLD_HEADER_BYTES + 1));   // long
        CHECK(client.request(server.boundPort(), "OTHER", 2, 1));               // session
        CHECK(client.request(server.boundPort(), "VENUE", 3, 0));               // count 0
        CHECK(client.request(server.boundPort(), "VENUE", 7, 1));               // good
        // Datagrams from one socket arrive in order, so the first answer is
        // the good request's: none of the others was answered.
        const std::vector<uint8_t> pkt = client.recv();
        CHECK(!pkt.empty());
        CHECK(headerOf(pkt).sequenceNumber == 7 && headerOf(pkt).messageCount == 1);
        CHECK(server.requestsIgnored() == 4);
        CHECK(server.requestsServed() == 1);
        CHECK(server.messagesResent() == 1);
    } END
}

void test_AnswerIsCappedAndPackedToTheMtu() {
    TEST(AnswerIsCappedAndPackedToTheMtu) {
        MoldPacketJournal journal(1000);
        fill(journal, 1, 1000);
        MoldRequestLimits limits;
        limits.maxReplay = 200;
        MoldRequestServer server(journal, "VENUE", limits);
        CHECK(server.start());
        Udp client;
        CHECK(client.request(server.boundPort(), "VENUE", 1, 65535));
        uint64_t next = 1;
        size_t packets = 0;
        while (next <= 200) {
            const std::vector<uint8_t> pkt = client.recv();
            CHECK(!pkt.empty() && pkt.size() <= MOLD_DEFAULT_MTU);
            const MoldHeader h = headerOf(pkt);
            CHECK(h.sequenceNumber == next);
            next += h.messageCount;
            ++packets;
        }
        CHECK(next == 201);
        // 32 bytes per message (2 + 30): 45 fill a 1472-byte datagram.
        CHECK(packets == (200 + 44) / 45);
        CHECK(server.messagesResent() == 200);
        // Counted after the send, so the client can have the last packet first.
        CHECK(waitFor([&] { return server.packetsResent() == packets; }));
    } END
}

void test_NumbersNotHeldAreNotAnswered() {
    TEST(NumbersNotHeldAreNotAnswered) {
        MoldPacketJournal journal(100);
        fill(journal, 1, 5);
        fill(journal, 9, 12);                    // 6..8 never sent (a crash's skip)
        MoldRequestServer server(journal, "VENUE");
        CHECK(server.start());
        Udp client;
        CHECK(client.request(server.boundPort(), "VENUE", 50, 10));   // not yet sent
        CHECK(client.request(server.boundPort(), "VENUE", 3, 10));    // 3..12
        std::vector<uint8_t> pkt = client.recv();
        CHECK(headerOf(pkt).sequenceNumber == 3 && headerOf(pkt).messageCount == 3);
        pkt = client.recv();
        CHECK(headerOf(pkt).sequenceNumber == 9 && headerOf(pkt).messageCount == 4);
        CHECK(server.requestsServed() == 2);
        CHECK(server.messagesResent() == 7);
    } END
}

constexpr uint64_t kSecond = 1'000'000'000;
constexpr uint32_t kSubscriber = 1;   // any number does: a source is only a key

void test_EachSourceAndTheServerHaveABudget() {
    TEST(EachSourceAndTheServerHaveABudget) {
        MoldRequestLimits limits;
        limits.perSourceRate  = 10;
        limits.perSourceBurst = 20;
        limits.globalRate     = 10;
        limits.globalBurst    = 50;
        const uint64_t t0 = kSecond;
        MoldRequestBudget budget(limits, t0);
        CHECK(budget.allow(1, 15, t0));
        CHECK(!budget.allow(1, 6, t0));           // 5 left, and a refusal spends nothing:
        CHECK(budget.allow(1, 5, t0));            // they are still there
        CHECK(budget.allow(2, 20, t0));           // another source, another budget
        CHECK(!budget.allow(3, 11, t0));          // 10 left for the whole server
        CHECK(budget.allow(3, 10, t0));
        CHECK(!budget.allow(4, 1, t0));
        CHECK(!budget.allow(1, 1, t0 + kSecond / 20));   // half a datagram refilled
        CHECK(budget.allow(1, 10, t0 + kSecond));        // a second's worth, for both
        CHECK(!budget.allow(1, 1, t0 + kSecond));
        // However long the silence, no more than the burst.
        CHECK(!budget.allow(1, 21, t0 + 1000 * kSecond));
        CHECK(budget.allow(1, 20, t0 + 1000 * kSecond));
    } END
}

void test_ForgedSourcesCannotGrowOrResetTheTable() {
    TEST(ForgedSourcesCannotGrowOrResetTheTable) {
        MoldRequestLimits limits;
        limits.maxSources = 64;
        const uint64_t t0 = kSecond;
        MoldRequestBudget budget(limits, t0);
        CHECK(budget.allow(kSubscriber, limits.perSourceBurst, t0));
        CHECK(!budget.allow(kSubscriber, 1, t0));
        // Everything the server has left goes to forged sources, and then
        // many more ask in vain.
        for (uint32_t forged = 100; forged < 10'000; ++forged) {
            budget.allow(forged, limits.perSourceBurst / 2, t0);
            CHECK(budget.sources() <= limits.maxSources);
        }
        CHECK(!budget.allow(kSubscriber, 1, t0));

        // A table full of sources that have spent something takes no new one,
        // until one of them has its whole budget back.
        limits.maxSources = 2;
        MoldRequestBudget full(limits, t0);
        CHECK(full.allow(1, 1, t0));
        CHECK(full.allow(2, limits.perSourceBurst, t0));
        CHECK(!full.allow(3, 1, t0));
        CHECK(full.allow(3, 1, t0 + kSecond / 10));   // 1's is back, 2's is not
        CHECK(full.sources() == 2);
        CHECK(!full.allow(2, limits.perSourceBurst, t0 + kSecond / 10));
    } END
}

void test_ByDefaultAWholeWindowComesBackInSeconds() {
    TEST(ByDefaultAWholeWindowComesBackInSeconds) {
        const MoldRequestLimits limits;
        const uint64_t t0 = kSecond;
        uint64_t now = t0;
        MoldRequestBudget budget(limits, t0);
        // One subscriber that lost everything the in-memory journal holds and
        // asks again 10 ms after each request that got no answer.
        for (uint32_t got = 0; got < 65536; got += limits.maxReplay) {
            while (!budget.allow(kSubscriber, moldAnswerDatagrams(limits.maxReplay), now)) {
                now += kSecond / 100;
                CHECK(now - t0 <= 5 * kSecond);
            }
        }
        // And a gap of ten thousand messages without waiting at all.
        MoldRequestBudget fresh(limits, t0);
        for (uint32_t got = 0; got < 10'000; got += limits.maxReplay)
            CHECK(fresh.allow(kSubscriber, moldAnswerDatagrams(limits.maxReplay), t0));
    } END
}

void test_RequestsOverBudgetGetNoAnswer() {
    TEST(RequestsOverBudgetGetNoAnswer) {
        // The longest messages a journal takes: the most datagrams an answer needs.
        MoldPacketJournal journal(256);
        for (uint64_t s = 1; s <= 256; ++s) {
            uint8_t msg[MOLD_STORE_MAX_PAYLOAD] = {};
            writeU64BE(msg, s);
            journal.record(s, msg, sizeof msg);
        }
        MoldRequestLimits limits;
        limits.perSourceRate  = 0;                // no refill: what is spent is spent
        limits.perSourceBurst = 2 * moldAnswerDatagrams(256);
        MoldRequestServer server(journal, "VENUE", limits);
        CHECK(server.start());
        Udp client;
        for (int i = 0; i < 10; ++i)
            CHECK(client.request(server.boundPort(), "VENUE", 1, 65535));
        CHECK(waitFor([&] { return server.requestsServed() + server.requestsThrottled() == 10; }));
        CHECK(server.requestsServed() == 2);
        CHECK(server.requestsThrottled() == 8);
        CHECK(server.messagesResent() == 2 * 256);
        // The two answers used exactly what they were charged, and no datagram
        // left for the eight.
        CHECK(server.packetsResent() + server.sendFailures() == limits.perSourceBurst);
    } END
}

void test_EphemeralPortAndBadBindRefuses() {
    TEST(EphemeralPortAndBadBindRefuses) {
        MoldPacketJournal journal(10);
        MoldRequestServer server(journal, "VENUE");   // 127.0.0.1, port 0
        CHECK(server.start());
        CHECK(server.boundPort() != 0);
        Udp client;
        CHECK(client.request(server.boundPort(), "VENUE", 1, 0));
        CHECK(waitFor([&] { return server.requestsIgnored() == 1; }));

        MoldRequestServer bad(journal, "VENUE");
        bad.setBindAddress("not-an-address");
        CHECK(!bad.start());

        ItchVenueFeedConfig cfg;
        cfg.session         = "VENUE";
        cfg.destIp          = "127.0.0.1";
        cfg.destPort        = 32500;             // this lane's range; nobody reads it
        cfg.moldRequest     = true;
        cfg.moldRequestBind = "not-an-address";
        ItchVenueFeed feed(cfg);
        std::string err;
        CHECK(!feed.start(err));
        CHECK(err.find("re-request server") != std::string::npos);
    } END
}

int main() {
    std::cout << "MoldRequestServerTest\n";
    test_DroppedDatagramsComeBackOverMoldUdp();
    test_MalformedRequestsAreIgnored();
    test_AnswerIsCappedAndPackedToTheMtu();
    test_NumbersNotHeldAreNotAnswered();
    test_EachSourceAndTheServerHaveABudget();
    test_ForgedSourcesCannotGrowOrResetTheTable();
    test_ByDefaultAWholeWindowComesBackInSeconds();
    test_RequestsOverBudgetGetNoAnswer();
    test_EphemeralPortAndBadBindRefuses();
    std::cout << tests_passed << " passed, " << tests_failed << " failed\n";
    return tests_failed == 0 ? 0 : 1;
}
