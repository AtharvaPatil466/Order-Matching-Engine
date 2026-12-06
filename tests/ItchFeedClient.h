#pragma once
//
// ItchFeedClient — a test-side subscriber to the venue's ITCH 5.0 feed, built
// only from what a real subscriber has: MoldUDP64 datagrams on a UDP socket and
// a SoupBinTCP connection to the retransmission service.
//
// What it does, in order, for every datagram:
//   * keeps it only if it carries the expected MoldUDP64 session;
//   * drops it on purpose if the test asked for that sequence (dropSequences);
//   * hands it to MoldUDP64Subscriber, which detects gaps and duplicates;
//   * applies messages strictly in sequence order, up to the contiguous front
//     (MoldUDP64Subscriber delivers in ARRIVAL order — MD-2 — so a message
//     that lands ahead of a hole waits here until the hole is filled);
//   * if a hole is open and a retransmission port is set, re-requests it over
//     SoupBinTCP (ItchRetransmissionService's 11-byte 'R' request) and feeds
//     what comes back through the same path, so recovered and live messages
//     meet one dedup rule.
//
// Book rules, which are the subscriber rules docs/Runbook.md gives:
//   * one displayed book per stock locate (symbol id), rebuilt with
//     ItchBookReplay: 'A' 'E' 'C' 'X' 'D';
//   * 'S' with ITCH_SE_RESYNC: clear that locate's book and rebuild it from
//     what follows (the publisher sends a 'D' per announced order, then an 'A'
//     per displayed order);
//   * 'S' with ITCH_SE_START_OF_MESSAGES: a new engine life. Clear every book;
//     the start-of-day snapshot that follows rebuilds them;
//   * 'H': the locate's trading state, kept as a history.
//
// A message the book cannot apply (an 'E' for an order never added, a
// reduction past the displayed shares) is feed drift. It is recorded in
// error(), never guessed around, so a test can fail on it.
//
// Threading: one receive thread does everything above under one mutex,
// including the blocking recovery; the accessors take the same mutex.

#include "ItchBookReplay.h"
#include "ItchProtocol.h"
#include "ItchRetransmissionService.h"  // buildRetransmitRequest, ITCH_RETRANSMIT_*
#include "MoldUDP64.h"
#include "SoupBinTCP.h"
#include "SoupBinTcpFramer.h"
#include "WireBytes.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace OrderMatcher {
namespace testing {

class ItchFeedClient {
public:
    explicit ItchFeedClient(std::string session) : session_(std::move(session)) {
        mold_.setExpectedSession(session_);
        mold_.setOnMessage([this](uint64_t seq, const uint8_t* d, size_t n) {
            pending_.emplace(seq, std::vector<uint8_t>(d, d + n));
        });
    }
    ~ItchFeedClient() { stop(); }

    ItchFeedClient(const ItchFeedClient&) = delete;
    ItchFeedClient& operator=(const ItchFeedClient&) = delete;

    // Where to recover gaps from; 0 (the default) leaves them open.
    void setRetransmitPort(uint16_t port) {
        const std::lock_guard<std::mutex> lock(mu_);
        retransmitPort_ = port;
    }

    // Live datagrams whose first sequence is in `seqs` are discarded on
    // arrival, as if the network lost them.
    void dropSequences(std::set<uint64_t> seqs) {
        const std::lock_guard<std::mutex> lock(mu_);
        drop_ = std::move(seqs);
    }

    // Bind 127.0.0.1:`port` (0 picks one; port() reports it) and start receiving.
    bool start(uint16_t port = 0) {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;
        const int rcvBuf = 8 << 20;  // a recovery stalls this thread; let the kernel hold the rest
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        timeval tv{0, 100 * 1000};   // so the loop sees stop()
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        ::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        running_.store(true);
        thread_ = std::thread([this] { recvLoop(); });
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
        ::close(fd_);
        fd_ = -1;
    }

    uint16_t port() const { return port_; }
    const std::string& session() const { return session_; }

    // ── What the client has rebuilt. Every accessor locks. ──────────────
    template <typename F>
    auto locked(F f) const {
        const std::lock_guard<std::mutex> lock(mu_);
        return f();
    }

    // The next sequence it will apply: everything below has been applied.
    uint64_t nextExpected() const { return locked([&] { return mold_.nextExpectedSequence(); }); }
    // The displayed book of `locate`, as price -> shares per side.
    std::map<Price, Quantity> depth(uint16_t locate, Side side) const {
        return locked([&] {
            const auto it = books_.find(locate);
            return it == books_.end() ? std::map<Price, Quantity>{} : it->second.depth(side);
        });
    }
    // Orders the book of `locate` holds (an 'E' to zero still counts until its 'D').
    size_t liveOrders(uint16_t locate) const {
        return locked([&] {
            const auto it = books_.find(locate);
            return it == books_.end() ? size_t{0} : it->second.liveCount();
        });
    }
    // Every 'H' state for `locate`, oldest first.
    std::vector<char> tradingStates(uint16_t locate) const {
        return locked([&] {
            const auto it = states_.find(locate);
            return it == states_.end() ? std::vector<char>{} : it->second;
        });
    }
    // Every 'S' event code applied, oldest first.
    std::vector<char> systemEvents() const { return locked([&] { return events_; }); }
    // The first sequence of every live data datagram in this session, in
    // arrival order, dropped ones included.
    std::vector<uint64_t> datagramSequences() const { return locked([&] { return arrivals_; }); }
    uint64_t dropped() const { return locked([&] { return dropped_; }); }
    uint64_t recoveredMessages() const { return locked([&] { return recovered_; }); }
    uint64_t resyncs() const { return locked([&] { return resyncs_; }); }
    // The first thing that went wrong (feed drift, a failed recovery), or "".
    std::string error() const { return locked([&] { return error_; }); }

    // Poll `done` (called under no lock) until it holds or `timeoutMs` passes.
    template <typename F>
    static bool waitUntil(F done, int timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return true;
    }

private:
    void recvLoop() {
        std::vector<uint8_t> buf(64 * 1024);
        while (running_.load()) {
            const ssize_t n = ::recv(fd_, buf.data(), buf.size(), 0);
            if (n <= 0) continue;  // timeout: look at running_ again
            const std::lock_guard<std::mutex> lock(mu_);
            onDatagram(buf.data(), static_cast<size_t>(n));
            recoverIfBehind();
        }
    }

    void onDatagram(const uint8_t* data, size_t len) {
        MoldHeader h;
        if (!moldReadHeader(data, len, h) || h.session != session_) {
            mold_.feedPacket(data, len);  // counts it; applies nothing
            return;
        }
        if (h.messageCount == MOLD_HEARTBEAT) {
            // Its sequence is the next one the publisher will use.
            if (h.sequenceNumber > 0) highest_ = std::max(highest_, h.sequenceNumber - 1);
        } else if (h.messageCount != MOLD_END_OF_SESSION) {
            arrivals_.push_back(h.sequenceNumber);
            highest_ = std::max(highest_, h.sequenceNumber + h.messageCount - 1);
            if (drop_.count(h.sequenceNumber)) {
                ++dropped_;
                return;
            }
        }
        mold_.feedPacket(data, len);
        applyContiguous();
    }

    // Apply every buffered message below the contiguous front, in order.
    void applyContiguous() {
        const uint64_t front = mold_.nextExpectedSequence();
        while (!pending_.empty() && pending_.begin()->first < front) {
            apply(pending_.begin()->second);
            pending_.erase(pending_.begin());
        }
    }

    void apply(const std::vector<uint8_t>& m) {
        if (m.empty() || itchMessageSize(m[0]) != m.size()) {
            fail("a message of " + std::to_string(m.size()) + " bytes is not one ITCH message");
            return;
        }
        const uint8_t* p = m.data();
        const uint16_t locate = readU16BE(p + 1);
        switch (p[0]) {
        case ITCH_MT_SYSTEM_EVENT:
            events_.push_back(static_cast<char>(p[11]));
            if (p[11] == static_cast<uint8_t>(ITCH_SE_RESYNC)) {
                books_.erase(locate);
                ++resyncs_;
            } else if (p[11] == static_cast<uint8_t>(ITCH_SE_START_OF_MESSAGES)) {
                books_.clear();
            }
            return;
        case ITCH_MT_TRADING_ACTION:
            states_[locate].push_back(static_cast<char>(p[19]));
            return;
        default:
            try {
                books_[locate].applyMessage(p);
            } catch (const std::exception& e) {
                fail("locate " + std::to_string(locate) + ": " + e.what());
            }
        }
    }

    // A hole is open below what has arrived: fetch it.
    void recoverIfBehind() {
        if (retransmitPort_ == 0) return;
        for (uint64_t from = mold_.nextExpectedSequence(); from <= highest_;
             from = mold_.nextExpectedSequence()) {
            const uint64_t want = std::min<uint64_t>(highest_ - from + 1, ITCH_RETRANSMIT_MAX_REPLAY);
            if (!recover(from, static_cast<uint16_t>(want))) return;  // the next datagram retries
            applyContiguous();
        }
    }

    // One SoupBinTCP connection: log in, ask for [from, from + count), and feed
    // each SequencedData packet back as a one-message MoldUDP64 packet. False
    // when nothing new arrived.
    bool recover(uint64_t from, uint16_t count) {
        const int fd = connectLoopback(retransmitPort_);
        if (fd < 0) return fail("retransmission: cannot connect to port " +
                                std::to_string(retransmitPort_));
        uint8_t out[3 + SOUP_SIZE_LOGIN_REQUEST_PAYLOAD + 3 + ITCH_RETRANSMIT_REQUEST_BYTES];
        size_t n = soupWriteLoginRequest(out, "", "", "", 0);  // blank session = the current one
        uint8_t req[ITCH_RETRANSMIT_REQUEST_BYTES];
        buildRetransmitRequest(req, from, count);
        n += soupWriteEnvelope(out + n, SOUP_PT_UNSEQUENCED_DATA, req, sizeof(req));
        const bool sent = ::send(fd, out, n, MSG_NOSIGNAL) == static_cast<ssize_t>(n);

        uint64_t got = 0;
        bool done = !sent;
        SoupBinTcpFramer framer;
        framer.setOnPacket([&](const SoupPacket& pkt) {
            if (pkt.type == SOUP_PT_LOGIN_REJECTED) {
                done = true;
                fail("retransmission: login rejected");
            } else if (pkt.type == SOUP_PT_END_OF_SESSION) {
                done = true;  // the service's answer to a range it no longer holds
                fail("retransmission: sequence " + std::to_string(from) + " has aged out");
            } else if (pkt.type == SOUP_PT_SEQUENCED_DATA) {
                feedRecovered(from + got, pkt.payload, pkt.payloadLen);
                if (++got == count) done = true;
            }
        });
        char buf[4096];
        while (!done) {
            const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
            if (r <= 0 || !framer.feed(buf, static_cast<size_t>(r))) break;  // timeout or close
        }
        ::close(fd);
        return got > 0;
    }

    void feedRecovered(uint64_t seq, const uint8_t* payload, size_t len) {
        std::vector<uint8_t> pkt(MOLD_HEADER_BYTES + 2 + len);
        moldWriteHeader(pkt.data(), session_, seq, 1);
        writeU16BE(pkt.data() + MOLD_HEADER_BYTES, static_cast<uint16_t>(len));
        if (len > 0) std::memcpy(pkt.data() + MOLD_HEADER_BYTES + 2, payload, len);
        const size_t before = pending_.size();
        mold_.feedPacket(pkt.data(), pkt.size());
        recovered_ += pending_.size() - before;
    }

    static int connectLoopback(uint16_t port) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        timeval tv{1, 0};  // a range that never comes ends the attempt, not the test
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    }

    bool fail(const std::string& what) {
        if (error_.empty()) error_ = what;
        return false;
    }

    const std::string session_;
    int fd_{-1};
    uint16_t port_{0};
    std::atomic<bool> running_{false};
    std::thread thread_;

    mutable std::mutex mu_;  // everything below
    MoldUDP64Subscriber mold_;
    std::map<uint64_t, std::vector<uint8_t>> pending_;  // delivered, not yet applied
    std::map<uint16_t, ItchBookReplay> books_;
    std::map<uint16_t, std::vector<char>> states_;
    std::vector<char> events_;
    std::vector<uint64_t> arrivals_;
    std::set<uint64_t> drop_;
    uint16_t retransmitPort_{0};
    uint64_t highest_{0};  // the highest sequence known to exist
    uint64_t dropped_{0};
    uint64_t recovered_{0};
    uint64_t resyncs_{0};
    std::string error_;
};

}  // namespace testing
}  // namespace OrderMatcher
