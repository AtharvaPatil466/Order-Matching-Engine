// ItchUdpTransportTest — exercises the UDP multicast transport for
// ITCH-over-MoldUDP64 end-to-end over real loopback sockets.
//
// The codec (MoldUDP64) and protocol semantics (gap detection,
// retransmit handling) are already covered in MoldUDP64Test. This
// test pins the OS-level wiring:
//
//   1. Publisher actually sends UDP datagrams reachable by a
//      subscriber on loopback.
//   2. Multiple application messages batched into one datagram
//      round-trip intact.
//   3. Heartbeat datagrams are delivered and parsed.
//   4. EndOfSession datagrams fire the subscriber's onEos.
//
// Tests use unicast 127.0.0.1 (not multicast) for portability —
// real multicast requires per-OS group routing config that varies
// between Linux/macOS/CI.

#include "ItchProtocol.h"
#include "ItchUdpTransport.h"
#include "MoldUDP64.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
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

// Wait until `predicate` returns true, polling every 10ms up to a
// deadline. UDP is async — the subscriber's recv thread may not
// have processed the datagram by the time the publisher's send()
// returns, so we busy-poll with a sensible cap.
template <typename F>
bool waitFor(F predicate, int deadlineMs = 1000) {
    auto start = std::chrono::steady_clock::now();
    while (!predicate()) {
        if (std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count() > deadlineMs) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

void test_UdpSingleMessageRoundtrip() {
    TEST(UdpSingleMessageRoundtrip) {
        ItchUdpSubscriber sub;
        std::vector<std::vector<uint8_t>> received;
        std::mutex mtx;
        sub.mold().setOnMessage(
            [&](uint64_t /*seq*/, const uint8_t* d, size_t n) {
                std::lock_guard<std::mutex> lk(mtx);
                received.emplace_back(d, d + n);
            });
        CHECK(sub.start("127.0.0.1", /*port=*/0));
        uint16_t port = sub.boundPort();
        CHECK(port != 0);

        ItchUdpPublisher pub("FEED");
        CHECK(pub.start("127.0.0.1", port));

        const char* msg = "HELLO_ITCH";
        pub.publish(msg, std::strlen(msg));
        pub.flush();

        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(mtx); return !received.empty(); }));
        {
            std::lock_guard<std::mutex> lk(mtx);
            CHECK(received.size() == 1);
            CHECK(std::string(received[0].begin(), received[0].end()) == "HELLO_ITCH");
        }

        pub.stop();
        sub.stop();
    } END
}

void test_UdpBatchedMessagesInOnePacket() {
    TEST(UdpBatchedMessagesInOnePacket) {
        ItchUdpSubscriber sub;
        std::vector<uint64_t> seqs;
        std::mutex mtx;
        sub.mold().setOnMessage(
            [&](uint64_t seq, const uint8_t*, size_t) {
                std::lock_guard<std::mutex> lk(mtx);
                seqs.push_back(seq);
            });
        CHECK(sub.start("127.0.0.1", 0));
        uint16_t port = sub.boundPort();

        ItchUdpPublisher pub("FEED");
        CHECK(pub.start("127.0.0.1", port));

        // Batch three messages into a single flush — they should all
        // arrive in a single datagram and be delivered in order.
        pub.publish("A", 1);
        pub.publish("B", 1);
        pub.publish("C", 1);
        pub.flush();

        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(mtx); return seqs.size() == 3; }));
        {
            std::lock_guard<std::mutex> lk(mtx);
            CHECK(seqs[0] == 1 && seqs[1] == 2 && seqs[2] == 3);
            CHECK(pub.datagramsSent() == 1
                  && "three batched messages → one datagram on the wire");
        }

        pub.stop(); sub.stop();
    } END
}

void test_UdpHeartbeatDelivered() {
    TEST(UdpHeartbeatDelivered) {
        ItchUdpSubscriber sub;
        CHECK(sub.start("127.0.0.1", 0));

        ItchUdpPublisher pub("F");
        CHECK(pub.start("127.0.0.1", sub.boundPort()));

        pub.sendHeartbeat();

        CHECK(waitFor([&] { return sub.mold().heartbeatsReceived() >= 1; }));

        pub.stop(); sub.stop();
    } END
}

void test_UdpEndOfSession() {
    TEST(UdpEndOfSession) {
        ItchUdpSubscriber sub;
        std::atomic<bool> eosFired{false};
        sub.mold().setOnEndOfSession([&] { eosFired.store(true); });
        CHECK(sub.start("127.0.0.1", 0));

        ItchUdpPublisher pub("F");
        CHECK(pub.start("127.0.0.1", sub.boundPort()));
        pub.sendEndOfSession();

        CHECK(waitFor([&] { return eosFired.load(); }));

        pub.stop(); sub.stop();
    } END
}

void test_UdpItchAddOrderEndToEnd() {
    TEST(UdpItchAddOrderEndToEnd) {
        // Real ITCH frame over real UDP through MoldUDP64. Confirms
        // the bytes preserve byte-exactly through the whole stack.
        ItchUdpSubscriber sub;
        std::vector<uint8_t> received;
        std::mutex mtx;
        sub.mold().setOnMessage(
            [&](uint64_t, const uint8_t* d, size_t n) {
                std::lock_guard<std::mutex> lk(mtx);
                received.assign(d, d + n);
            });
        CHECK(sub.start("127.0.0.1", 0));

        ItchUdpPublisher pub("ITCH1");
        CHECK(pub.start("127.0.0.1", sub.boundPort()));

        uint8_t itch[ITCH_SIZE_ADD_ORDER];
        encodeAddOrder(itch, /*locate=*/7, /*tracking=*/0,
                       /*ts=*/0x010203040506ULL, /*ref=*/12345,
                       Side::Sell, /*shares=*/250, /*stock=*/42,
                       /*price=*/2500);
        pub.publish(itch, sizeof(itch));
        pub.flush();

        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(mtx); return received.size() == ITCH_SIZE_ADD_ORDER; }));
        // Wire bytes match exactly: type byte, order ref, shares.
        {
            std::lock_guard<std::mutex> lk(mtx);
            CHECK(received[0] == ITCH_MT_ADD_ORDER);
            CHECK(readU64BE(received.data() + 11) == 12345ULL);
            CHECK(readU32BE(received.data() + 20) == 250);
            CHECK(received[19] == 'S');
        }

        pub.stop(); sub.stop();
    } END
}

// MD-7. stop() then start() built a new MoldUDP64Publisher at sequence 1 under
// the same session. A subscriber already past 1 took every new message for a
// duplicate and dropped it — a silent blackout until the counter climbed back
// past where it was — and the feed's journal then held two different messages
// under each reused sequence number.
void test_UdpPublisherRestartContinuesSequence() {
    TEST(UdpPublisherRestartContinuesSequence) {
        ItchUdpSubscriber sub;
        std::vector<uint64_t> seqs;
        std::mutex mtx;
        sub.mold().setOnMessage([&](uint64_t seq, const uint8_t*, size_t) {
            std::lock_guard<std::mutex> lk(mtx);
            seqs.push_back(seq);
        });
        CHECK(sub.start("127.0.0.1", 0));

        ItchUdpPublisher pub("FEED");
        CHECK(pub.start("127.0.0.1", sub.boundPort()));
        for (const char* m : {"A", "B", "C"}) { pub.publish(m, 1); pub.flush(); }
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(mtx); return seqs.size() == 3; }));

        pub.stop();
        CHECK(pub.start("127.0.0.1", sub.boundPort()));
        pub.publish("D", 1);
        pub.flush();

        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(mtx); return seqs.size() == 4; })
              && "the subscriber dropped the restarted publisher's message");
        {
            std::lock_guard<std::mutex> lk(mtx);
            CHECK(seqs[3] == 4);
        }
        CHECK(pub.nextSequence() == 5);
        pub.stop(); sub.stop();
    } END
}

// MD-18. The sink ignored sendto()'s result and counted every datagram as
// sent, so a feed that was failing to send looked healthy. A datagram past the
// largest UDP payload (65,507 bytes) is refused by every kernel.
void test_UdpSendFailureIsNotCountedAsSent() {
    TEST(UdpSendFailureIsNotCountedAsSent) {
        ItchUdpSubscriber sub;
        CHECK(sub.start("127.0.0.1", 0));
        ItchUdpPublisher pub("FEED", /*mtu=*/100000);
        CHECK(pub.start("127.0.0.1", sub.boundPort()));

        std::vector<uint8_t> big(40000, 'x');
        pub.publish(big.data(), static_cast<uint16_t>(big.size()));
        pub.publish(big.data(), static_cast<uint16_t>(big.size()));
        pub.flush();                          // one 80,044-byte datagram

        CHECK(pub.datagramsSent() == 0 && "a refused datagram was counted as sent");
        CHECK(pub.sendFailures() == 1);
        pub.stop(); sub.stop();
    } END
}

// Line B carries the same bytes, and neither line's failures touch the other.
void test_UdpSecondLine() {
    TEST(UdpSecondLine) {
        ItchUdpSubscriber a, b;
        CHECK(a.start("127.0.0.1", 0) && b.start("127.0.0.1", 0));
        ItchUdpPublisher pub("FEED");
        pub.setLineB("127.0.0.1", b.boundPort());
        CHECK(pub.start("127.0.0.1", a.boundPort()));
        for (int i = 0; i < 5; ++i) {
            pub.publish("X", 1);
            pub.flush();
        }
        CHECK(waitFor([&] { return a.mold().messagesDelivered() == 5 && b.mold().messagesDelivered() == 5; }));
        CHECK(a.mold().gapsObserved() == 0 && b.mold().gapsObserved() == 0);
        CHECK(pub.datagramsSent() == 5 && pub.datagramsSentB() == 5);
        CHECK(pub.sendFailures() == 0 && pub.sendFailuresB() == 0);
        pub.stop();

        // A line refused by the kernel (a broadcast address without
        // SO_BROADCAST) counts its own failures; the other still delivers.
        ItchUdpPublisher broken("FEED");
        broken.setNextSequence(6);
        broken.setLineB("127.0.0.1", b.boundPort());
        CHECK(broken.start("255.255.255.255", 9));
        broken.publish("Y", 1);
        broken.flush();
        CHECK(waitFor([&] { return b.mold().messagesDelivered() == 6; }));
        CHECK(broken.sendFailures() == 1 && broken.datagramsSent() == 0);
        CHECK(broken.sendFailuresB() == 0 && broken.datagramsSentB() == 1);
        broken.stop(); a.stop(); b.stop();
    } END
}

// Multicast leaves by the interface it is told to; one this host does not have
// is refused at start, on either line.
void test_UdpMulticastInterface() {
    TEST(UdpMulticastInterface) {
        ItchUdpSubscriber sub;
        CHECK(sub.start("0.0.0.0", 0));
        CHECK(sub.joinMulticastGroup("239.255.77.1", "127.0.0.1"));
        ItchUdpPublisher pub("FEED");
        pub.setInterface("127.0.0.1");
        CHECK(pub.start("239.255.77.1", sub.boundPort()));
        pub.publish("X", 1);
        pub.flush();
        CHECK(waitFor([&] { return sub.mold().messagesDelivered() == 1; }));
        pub.stop(); sub.stop();

        ItchUdpPublisher noA("FEED"), noB("FEED");
        noA.setInterface("192.0.2.1");
        CHECK(!noA.start("239.255.77.1", 9));
        noB.setLineB("239.255.77.2", 9, "192.0.2.1");
        CHECK(!noB.start("239.255.77.1", 9));
    } END
}

int main() {
    std::cout << "Running ItchUdpTransportTest\n";

    test_UdpSingleMessageRoundtrip();
    test_UdpBatchedMessagesInOnePacket();
    test_UdpHeartbeatDelivered();
    test_UdpEndOfSession();
    test_UdpItchAddOrderEndToEnd();
    test_UdpPublisherRestartContinuesSequence();
    test_UdpSendFailureIsNotCountedAsSent();
    test_UdpSecondLine();
    test_UdpMulticastInterface();

    std::cout << "\n" << tests_passed << " passed, "
              << tests_failed << " failed\n";
    return tests_failed > 0 ? 1 : 0;
}
