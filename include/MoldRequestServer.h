#pragma once

// MoldRequestServer — the standard MoldUDP64 re-request server, over UDP.
//
// An off-the-shelf ITCH client recovers a gap by sending a request packet to
// the venue's re-request port: 20 bytes, the downstream header's shape —
//   Session [10 ASCII, space-padded] | SequenceNumber [u64 BE] | Count [u16 BE]
// The server answers to the request's source address and port with ordinary
// MoldUDP64 downstream packets (the same session, header sequence = the first
// message's number) carrying the requested messages from the feed's journal,
// packed up to the MTU. MoldUDP64 has no negative acknowledgement: numbers the
// journal does not hold are simply not in the answer (Rule 13.7 says what a
// subscriber that gets nothing back does).
//
// Ignored, counted and never answered: a packet that is not exactly 20 bytes,
// a session that is not this feed's, a count of 0.
//
// It is a UDP amplifier: a 20-byte request with a spoofed source makes the
// server send up to `maxReplay` messages at whoever the source names. So:
// at most `maxReplay` messages per request (a client that needs more asks
// again from the next number it lacks), a budget of bytes per source address
// and one for the whole server (MoldRequestLimits; an over-budget request is
// dropped, not answered), and loopback unless the caller binds elsewhere. The
// budgets bound what a forger can have sent, no more: a forged source spends
// the budget of the address it names, and enough of them spend the server's,
// so honest subscribers go unanswered. Rule 13.8 says what an operator does
// before binding a routable address.
//
// Threading: one thread of its own receives and answers on its own socket, so
// a burst of requests never runs on the feed's publishing thread. The journal
// copies a range under its lock and the answer is sent after (MoldPacketJournal
// .h), and sends never block (MSG_DONTWAIT; a full socket buffer drops the
// packet and counts it).

#include "MoldPacketJournal.h"
#include "MoldUDP64.h"
#include "RateLimiter.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace OrderMatcher {

// The budgets count datagrams of at most the MTU (1472 bytes of UDP payload),
// so N datagrams a second is at most N * 1472 bytes a second.
//
// The defaults, worked out for a subscriber that lost the whole in-memory
// window of 65536 messages: 256 requests of 256 messages, each charged 10
// datagrams (27 of the longest messages fit in one), so 2560 datagrams. The
// first 512 come from the burst and the rest at 512 a second: 4 s. A gap of up
// to 13000 messages is inside the burst and waits for nothing.
struct MoldRequestLimits {
    // Messages answered per request. The SoupBinTCP service serves 1024
    // (ITCH_RETRANSMIT_MAX_REPLAY) because a TCP peer has proved its address;
    // a UDP source has not, so this is smaller.
    uint16_t maxReplay      = 256;
    // Datagrams/s and burst per source IPv4 address: 0.75 MB/s (6 Mbit/s) at
    // most toward any one address. A burst below one answer's charge refuses
    // every request that long.
    uint64_t perSourceRate  = 512;
    uint64_t perSourceBurst = 512;
    // For the whole server, four such subscribers at once: 3 MB/s (24 Mbit/s).
    uint64_t globalRate     = 2048;
    uint64_t globalBurst    = 2048;
    // Distinct sources tracked at once: forged ones are free, so the table is
    // bounded. More than the server's budget can leave part-spent at one time,
    // so by default there is always room for a new source.
    size_t   maxSources     = 4096;
};

// What a request for `count` messages is charged: the datagrams its answer
// needs if every message is the longest the journal takes. Charged before the
// journal is read, so an over-budget request costs it nothing, and in full for
// numbers it turns out not to hold. (A range with a hole in it can take one
// datagram more: a new packet starts after the hole.)
inline uint64_t moldAnswerDatagrams(uint16_t count, size_t mtu = MOLD_DEFAULT_MTU) {
    const size_t perDatagram =
        std::max<size_t>(1, (mtu - MOLD_HEADER_BYTES) / (2 + MOLD_STORE_MAX_PAYLOAD));
    return (count + perDatagram - 1) / perDatagram;
}

// Who may still be sent how much. One thread; every `nowNs` is one monotonic
// clock's.
class MoldRequestBudget {
public:
    MoldRequestBudget(const MoldRequestLimits& limits, uint64_t nowNs)
        : limits_(limits), global_(limits.globalRate, limits.globalBurst, nowNs) {}

    // Spends `datagrams` of the source's budget and of the server's: both, or
    // neither when either is short.
    bool allow(uint32_t source, uint64_t datagrams, uint64_t nowNs) {
        auto it = perSource_.find(source);
        if (it == perSource_.end()) {
            if (perSource_.size() >= limits_.maxSources && !dropRefilled(nowNs)) return false;
            it = perSource_.emplace(source, TokenBucket(limits_.perSourceRate,
                                                        limits_.perSourceBurst, nowNs)).first;
        }
        TokenBucket& own = it->second;
        own.tryConsume(nowNs, 0);
        return own.availableTokens() >= datagrams && global_.tryConsume(nowNs, datagrams) &&
               own.tryConsume(nowNs, datagrams);
    }

    size_t sources() const { return perSource_.size(); }

private:
    // Forget the sources whose budget is whole again: a new entry would say the
    // same. Never one that has spent something, or a flood of forged sources
    // would hand it a new budget. False if that made no room.
    bool dropRefilled(uint64_t nowNs) {
        return std::erase_if(perSource_, [&](auto& entry) {
            entry.second.tryConsume(nowNs, 0);
            return entry.second.availableTokens() == limits_.perSourceBurst;
        }) > 0;
    }

    MoldRequestLimits                         limits_;
    TokenBucket                               global_;
    std::unordered_map<uint32_t, TokenBucket> perSource_;
};

class MoldRequestServer {
public:
    MoldRequestServer(MoldPacketJournal& journal, std::string session,
                      MoldRequestLimits limits = {}, size_t mtu = MOLD_DEFAULT_MTU)
        : journal_(journal), session_(std::move(session)), limits_(limits), mtu_(mtu),
          budget_(limits, steadyNs()) {
        writeFixedAscii(sessionField_, MOLD_SESSION_BYTES, session_);
    }

    ~MoldRequestServer() { stop(); }

    MoldRequestServer(const MoldRequestServer&)            = delete;
    MoldRequestServer& operator=(const MoldRequestServer&) = delete;

    // Before start(). Loopback by default.
    void setBindAddress(std::string ip) { bindIp_ = std::move(ip); }

    // Binds bindIp:port (0 = ephemeral; boundPort() reads it back) and starts
    // the server's thread. False if the address does not parse or bind.
    bool start(uint16_t port = 0) {
        if (running_.load()) return false;
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(port);
        sockaddr_in bound{};
        socklen_t   boundLen = sizeof bound;
        if (::inet_pton(AF_INET, bindIp_.c_str(), &addr.sin_addr) != 1 ||
            ::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::getsockname(fd_, reinterpret_cast<sockaddr*>(&bound), &boundLen) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        boundPort_ = ntohs(bound.sin_port);
        // So the thread notices stop() (shutdown() does not wake a UDP recv
        // everywhere).
        timeval tv{0, 100 * 1000};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        running_.store(true);
        thread_ = std::thread(&MoldRequestServer::serve, this);
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        ::shutdown(fd_, SHUT_RDWR);
        if (thread_.joinable()) thread_.join();
        ::close(fd_);
        fd_ = -1;
    }

    uint16_t boundPort()         const { return boundPort_; }
    uint64_t requestsServed()    const { return requestsServed_.load(std::memory_order_relaxed); }
    uint64_t requestsIgnored()   const { return requestsIgnored_.load(std::memory_order_relaxed); }
    uint64_t requestsThrottled() const { return requestsThrottled_.load(std::memory_order_relaxed); }
    uint64_t messagesResent()    const { return messagesResent_.load(std::memory_order_relaxed); }
    uint64_t packetsResent()     const { return packetsResent_.load(std::memory_order_relaxed); }
    uint64_t sendFailures()      const { return sendFailures_.load(std::memory_order_relaxed); }

private:
    void serve() {
        uint8_t buf[64];   // larger than a request, so a long packet shows as one
        while (running_.load()) {
            sockaddr_in from{};
            socklen_t   fromLen = sizeof from;
            const ssize_t n = ::recvfrom(fd_, buf, sizeof buf, 0,
                                         reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n < 0) continue;   // timeout or interrupted
            handle(buf, static_cast<size_t>(n), from);
        }
    }

    void handle(const uint8_t* p, size_t n, const sockaddr_in& from) {
        if (n != MOLD_HEADER_BYTES || std::memcmp(p, sessionField_, MOLD_SESSION_BYTES) != 0 ||
            readU16BE(p + 18) == 0) {
            requestsIgnored_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // A cap of 0 answers one message: replayRange reads a count of 0 as
        // "to the end of the journal", which would unbound the amplifier.
        const uint16_t cap   = limits_.maxReplay ? limits_.maxReplay : uint16_t{1};
        const uint16_t count = std::min(readU16BE(p + 18), cap);
        if (!budget_.allow(from.sin_addr.s_addr, moldAnswerDatagrams(count, mtu_), steadyNs())) {
            requestsThrottled_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        requestsServed_.fetch_add(1, std::memory_order_relaxed);
        answer(from, readU64BE(p + 10), count);
    }

    static uint64_t steadyNs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    // What the journal holds of [start, start + count), in order, packed into
    // downstream packets; a number the journal skips starts a new packet, since
    // a packet's messages are consecutive from its header's number.
    void answer(const sockaddr_in& to, uint64_t start, uint16_t count) {
        MoldUDP64Publisher out(
            session_,
            [this, &to](std::string_view bytes) {
                const ssize_t sent = ::sendto(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT,
                                              reinterpret_cast<const sockaddr*>(&to), sizeof to);
                auto& counter = sent == static_cast<ssize_t>(bytes.size()) ? packetsResent_
                                                                           : sendFailures_;
                counter.fetch_add(1, std::memory_order_relaxed);
            },
            mtu_);
        uint64_t next = 0;   // the number that continues the open packet
        journal_.replayRange(start, count, [&](uint64_t seq, const uint8_t* data, size_t len) {
            if (seq != next) {
                out.flush();
                out.setNextSequence(seq);
            }
            out.addMessage(data, static_cast<uint16_t>(len));
            next = seq + 1;
            messagesResent_.fetch_add(1, std::memory_order_relaxed);
        });
        out.flush();
    }

    MoldPacketJournal&    journal_;
    std::string           session_;
    MoldRequestLimits     limits_;
    size_t                mtu_;
    uint8_t               sessionField_[MOLD_SESSION_BYTES];
    std::string           bindIp_{"127.0.0.1"};
    int                   fd_{-1};
    uint16_t              boundPort_{0};
    std::atomic<bool>     running_{false};
    std::thread           thread_;
    MoldRequestBudget     budget_;   // the server's thread only

    std::atomic<uint64_t> requestsServed_{0};
    std::atomic<uint64_t> requestsIgnored_{0};
    std::atomic<uint64_t> requestsThrottled_{0};
    std::atomic<uint64_t> messagesResent_{0};
    std::atomic<uint64_t> packetsResent_{0};
    std::atomic<uint64_t> sendFailures_{0};
};

}  // namespace OrderMatcher
