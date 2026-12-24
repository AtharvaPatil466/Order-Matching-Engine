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
//   * one displayed book per symbol, rebuilt with ItchBookReplay: 'A' 'E' 'C'
//     'X' 'D'. A message's stock locate is its symbol id + 1; locate 0 carries
//     only the venue's own 'S' events;
//   * 'S' with ITCH_SE_RESYNC at a symbol's locate: clear that symbol's book
//     and rebuild it from what follows (a 'D' per announced order, 'H', then
//     an 'A' per displayed order);
//   * 'S' with ITCH_SE_START_OF_MESSAGES: a new engine life. Clear every book;
//     the start-of-day messages that follow rebuild them;
//   * 'H': the symbol's trading state, kept as a history.
//
// A venue with a second copy of the feed (--itch-dest-b): startLineB() before
// start() opens a second port, and its datagrams go through the same path, so
// whichever copy of a message arrives first is applied and the other is a
// duplicate. loseAlternately() loses every second data datagram of each line,
// a different half on each: neither line alone carries the feed.
//
// Instead of SoupBinTCP it can recover over UDP (setRequestPort): a standard
// 20-byte MoldUDP64 request (Rule 13.8) from a socket of its own, answered with
// ordinary downstream packets that take the same dedup path. A request goes
// out when the front sits below what has arrived, at most every 50 ms per
// front, and with no negative answer a hole the server does not hold stays
// open.
//
// A late joiner (Rule 13.11) starts deaf (setListening(false)), starts
// buffering the live feed when it joins (setListening(true)), then
// joinFromSnapshot(port): it applies the snapshot's books, steps its front to
// the End of Snapshot number N, drops what it buffered below N and applies the
// rest.
//
// Replicated venues (Rule 13.12): followTerms() makes `session` the name before
// the term. The client then takes the session with the highest term it has seen,
// starts it at 1 with empty books, and ignores every datagram of a lower one: a
// primary that was replaced and does not know it still heartbeats there.
//
// A range the service no longer holds (MatchingRules Rule 13.7: the part it
// holds, then End of Session 'Z') is lost for good. The client steps over it
// and every symbol's book goes stale: their messages are not applied until
// that symbol's next resync marker, or a start of messages, supersedes the
// loss. error() names any symbol still stale, so a test checking then fails.
//
// A message a live book cannot apply (an 'E' for an order never added, a
// reduction past the displayed shares) is feed drift. It is recorded in
// error(), never guessed around.
//
// Threading: one receive thread does everything above under one mutex,
// including the blocking recovery; the accessors take the same mutex.

#include "ItchBookReplay.h"
#include "ItchProtocol.h"
#include "ItchRetransmissionService.h"  // buildRetransmitRequest, ITCH_RETRANSMIT_*
#include "ItchSnapshotService.h"        // ITCH_MT_END_OF_SNAPSHOT
#include "MoldUDP64.h"
#include "SoupBinTCP.h"
#include "SoupBinTcpFramer.h"
#include "WireBytes.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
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
        mold_->setExpectedSession(session_);
        mold_->setOnMessage([this](uint64_t seq, const uint8_t* d, size_t n) {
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

    // Recover over UDP from this MoldUDP64 re-request port instead (0: no).
    void setRequestPort(uint16_t port) {
        const std::lock_guard<std::mutex> lock(mu_);
        requestPort_ = port;
    }

    // While false, live datagrams are discarded unseen: a subscriber that has
    // not joined the group yet. True (the default) receives them.
    void setListening(bool on) { listening_.store(on); }

    // Follow the venue from primary to primary. Before start(). `onSession` runs on
    // the receive thread with the term just taken and returns where to recover
    // that primary's gaps from (0: nowhere).
    void followTerms(std::function<uint16_t(uint64_t term)> onSession) {
        base_ = session_;
        onSession_ = std::move(onSession);
        session_ += std::string(6, '0');   // no primary yet: terms begin at 1
        mold_->setExpectedSession(session_);
    }

    // Live datagrams carrying any sequence in `seqs` are discarded on arrival,
    // as if the network lost them; each sequence is lost once, so what a
    // re-request brings back is kept.
    void dropSequences(std::set<uint64_t> seqs) {
        const std::lock_guard<std::mutex> lock(mu_);
        drop_ = std::move(seqs);
    }

    // Before start(): receive a second copy of the feed on portB().
    bool startLineB() { return openLine(fdB_, portB_, 0); }
    void loseAlternately() {
        const std::lock_guard<std::mutex> lock(mu_);
        loseAlternately_ = true;
    }

    // Bind 127.0.0.1:`port` (0 picks one; port() reports it) and start receiving.
    bool start(uint16_t port = 0) {
        if (!openLine(fd_, port_, port)) return false;
        reqFd_ = ::socket(AF_INET, SOCK_DGRAM, 0);   // UDP re-requests and their answers
        sockaddr_in any{};
        any.sin_family = AF_INET;
        ::inet_pton(AF_INET, "127.0.0.1", &any.sin_addr);
        if (reqFd_ < 0 || ::bind(reqFd_, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0) {
            stopSockets();
            return false;
        }
        running_.store(true);
        thread_ = std::thread([this] { recvLoop(); });
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (thread_.joinable()) thread_.join();
        stopSockets();
    }

    // Take a snapshot from the snapshot service on `port` and join from it:
    // the snapshot's books, then the buffered and later live messages from its
    // End of Snapshot number on. That number, or 0 (and error()) if no
    // complete snapshot came.
    uint64_t joinFromSnapshot(uint16_t port) {
        const Fetched snap = fetch(port, nullptr);
        const std::lock_guard<std::mutex> lock(mu_);
        const std::vector<uint8_t>* g = snap.messages.empty() ? nullptr : &snap.messages.back();
        if (!snap.ended || !g || g->size() != ITCH_SIZE_END_OF_SNAPSHOT ||
            (*g)[0] != ITCH_MT_END_OF_SNAPSHOT) {
            fail("snapshot: no complete snapshot from port " + std::to_string(port));
            return 0;
        }
        const std::string digits(g->begin() + 1, g->end());
        if (digits.find_first_not_of("0123456789") != std::string::npos) {
            fail("snapshot: End of Snapshot '" + digits + "' is not a number");
            return 0;
        }
        const uint64_t next = std::stoull(digits);
        for (size_t k = 0; k + 1 < snap.messages.size(); ++k) apply(snap.messages[k]);
        // Step the front to `next`: a placeholder for every number below it
        // not yet buffered, then everything below it is dropped unapplied.
        for (uint64_t seq = mold_->nextExpectedSequence(); seq < next; ++seq)
            feedRecovered(seq, nullptr, 0);
        pending_.erase(pending_.begin(), pending_.lower_bound(next));
        applyContiguous();
        return next;
    }

    // What the SoupBinTCP retransmission service on `port` answers for
    // [from, from + count): the Sequenced Data payloads, and whether it ended
    // the session ('Z': it no longer holds the part not sent).
    struct Fetched {
        std::vector<std::vector<uint8_t>> messages;
        bool ended = false;
        bool rejected = false;
        bool connected = false;
    };
    static Fetched fetchRange(uint16_t port, uint64_t from, uint16_t count) {
        uint8_t req[ITCH_RETRANSMIT_REQUEST_BYTES];
        buildRetransmitRequest(req, from, count);
        return fetch(port, req, count);
    }

    uint16_t port() const { return port_; }
    uint16_t portB() const { return portB_; }

    // ── What the client has rebuilt, by symbol id. Every accessor locks. ──
    template <typename F>
    auto locked(F f) const {
        const std::lock_guard<std::mutex> lock(mu_);
        return f();
    }

    std::string session() const { return locked([&] { return session_; }); }
    // Sessions taken since followTerms().
    uint64_t sessionsTaken() const { return locked([&] { return sessionsTaken_; }); }
    // The next sequence it will apply: everything below has been applied.
    uint64_t nextExpected() const { return locked([&] { return mold_->nextExpectedSequence(); }); }
    // The displayed book of `symbol`, as price -> shares per side.
    std::map<Price, Quantity> depth(SymbolId symbol, Side side) const {
        return locked([&] {
            const auto it = books_.find(symbol);
            return it == books_.end() ? std::map<Price, Quantity>{} : it->second.depth(side);
        });
    }
    // Orders the book of `symbol` holds (an 'E' to zero still counts until its 'D').
    size_t liveOrders(SymbolId symbol) const {
        return locked([&] {
            const auto it = books_.find(symbol);
            return it == books_.end() ? size_t{0} : it->second.liveCount();
        });
    }
    // Every 'H' state for `symbol`, oldest first.
    std::vector<char> tradingStates(SymbolId symbol) const {
        return locked([&] {
            const auto it = states_.find(symbol);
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
    // Sequences the service no longer held (stepped over, never applied).
    uint64_t lostMessages() const { return locked([&] { return lost_; }); }
    // MoldUDP64 heartbeats received in this session.
    uint64_t heartbeats() const { return locked([&] { return heartbeats_; }); }
    // Whether MoldUDP64 End of Session arrived, and the last 'S' event code
    // applied when it did (0 if none).
    bool endOfSession() const { return locked([&] { return endOfSession_; }); }
    char lastEventAtEndOfSession() const { return locked([&] { return eventAtEnd_; }); }
    // The bytes of message `seq` as applied, or empty if it was not.
    std::vector<uint8_t> received(uint64_t seq) const {
        return locked([&] {
            const auto it = received_.find(seq);
            return it == received_.end() ? std::vector<uint8_t>{} : it->second;
        });
    }
    // The first thing that went wrong (feed drift, a failed connection), or
    // the symbols a loss left stale, or "".
    std::string error() const {
        return locked([&] {
            if (!error_.empty() || !lossOpen_) return error_;
            std::string stale;
            std::set<SymbolId> symbols;
            for (const auto& [sym, book] : books_) symbols.insert(sym);
            for (const auto& [sym, history] : states_) symbols.insert(sym);
            for (const SymbolId sym : symbols)
                if (!resynced_.count(sym)) stale += " " + std::to_string(sym);
            return stale.empty() ? stale
                                 : std::to_string(lost_) + " lost message(s) and no resync since "
                                   "for symbol(s)" + stale;
        });
    }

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
    static bool openLine(int& fd, uint16_t& bound, uint16_t port) {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) return false;
        const int rcvBuf = 8 << 20;  // a recovery stalls this thread; let the kernel hold the rest
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        timeval tv{0, 100 * 1000};   // so the loop sees stop()
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            fd = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
        bound = ntohs(addr.sin_port);
        return true;
    }

    void stopSockets() {
        for (int* fd : {&fd_, &fdB_, &reqFd_}) {
            if (*fd >= 0) ::close(*fd);
            *fd = -1;
        }
    }

    void recvLoop() {
        std::vector<uint8_t> buf(64 * 1024);
        while (running_.load()) {
            // poll() skips a negative fd: no line B.
            pollfd fds[3] = {{fd_, POLLIN, 0}, {reqFd_, POLLIN, 0}, {fdB_, POLLIN, 0}};
            ::poll(fds, 3, 100);  // a timeout looks at running_ again
            for (const int line : {0, 1}) {
                const pollfd& p = fds[line == 0 ? 0 : 2];
                if (!(p.revents & POLLIN)) continue;
                const ssize_t n = ::recv(p.fd, buf.data(), buf.size(), 0);
                if (n > 0 && listening_.load()) {
                    const std::lock_guard<std::mutex> lock(mu_);
                    onDatagram(buf.data(), static_cast<size_t>(n), line);
                    recoverIfBehind();
                }
            }
            if (fds[1].revents & POLLIN) {
                const ssize_t n = ::recv(reqFd_, buf.data(), buf.size(), 0);
                const std::lock_guard<std::mutex> lock(mu_);
                if (n > 0) onAnswer(buf.data(), static_cast<size_t>(n));
            }
            // A UDP request may be lost or throttled: ask again on every pass.
            const std::lock_guard<std::mutex> lock(mu_);
            if (requestPort_ != 0) requestIfBehind();
        }
    }

    // A re-request's answer: an ordinary downstream packet, fed like a live
    // one but never dropped on purpose and never counted as an arrival.
    void onAnswer(const uint8_t* data, size_t len) {
        const size_t before = pending_.size();
        mold_->feedPacket(data, len);
        recovered_ += pending_.size() - before;
        applyContiguous();
    }

    void onDatagram(const uint8_t* data, size_t len, int line) {
        MoldHeader h;
        const bool isMold = moldReadHeader(data, len, h);
        if (isMold && onSession_ && isLaterTerm(h.session)) takeSession(h.session);
        if (!isMold || h.session != session_) {
            mold_->feedPacket(data, len);  // counts it; applies nothing
            return;
        }
        if (h.messageCount == MOLD_HEARTBEAT) {
            // Its sequence is the next one the publisher will use.
            ++heartbeats_;
            if (h.sequenceNumber > 0) highest_ = std::max(highest_, h.sequenceNumber - 1);
        } else if (h.messageCount == MOLD_END_OF_SESSION) {
            endOfSession_ = true;
            eventAtEnd_ = events_.empty() ? '\0' : events_.back();
        } else {
            if (loseAlternately_ && lineDatagrams_[line]++ % 2 == static_cast<uint64_t>(line)) {
                ++dropped_;
                return;
            }
            arrivals_.push_back(h.sequenceNumber);
            highest_ = std::max(highest_, h.sequenceNumber + h.messageCount - 1);
            const auto from = drop_.lower_bound(h.sequenceNumber);
            const auto to = drop_.lower_bound(h.sequenceNumber + h.messageCount);
            if (from != to) {
                drop_.erase(from, to);
                ++dropped_;
                return;
            }
        }
        mold_->feedPacket(data, len);
        applyContiguous();
    }

    bool isLaterTerm(const std::string& s) const {
        return s.size() == session_.size() && s.compare(0, base_.size(), base_) == 0 &&
               s.find_first_not_of("0123456789", base_.size()) == std::string::npos && s > session_;
    }

    void takeSession(const std::string& next) {
        session_ = next;
        mold_.emplace();
        mold_->setExpectedSession(session_);
        mold_->setOnMessage([this](uint64_t seq, const uint8_t* d, size_t n) {
            pending_.emplace(seq, std::vector<uint8_t>(d, d + n));
        });
        pending_.clear();
        received_.clear();
        books_.clear();
        resynced_.clear();
        lossOpen_ = endOfSession_ = false;
        highest_ = askedFrom_ = 0;
        ++sessionsTaken_;
        retransmitPort_ = onSession_(std::stoull(next.substr(base_.size())));
    }

    // Apply every buffered message below the contiguous front, in order.
    void applyContiguous() {
        const uint64_t front = mold_->nextExpectedSequence();
        while (!pending_.empty() && pending_.begin()->first < front) {
            apply(pending_.begin()->second);
            if (!pending_.begin()->second.empty())
                received_.insert(pending_.extract(pending_.begin()));
            else
                pending_.erase(pending_.begin());
        }
    }

    void apply(const std::vector<uint8_t>& m) {
        if (m.empty()) {  // a sequence the service no longer held: every book is in doubt
            ++lost_;
            lossOpen_ = true;
            resynced_.clear();
            return;
        }
        if (itchMessageSize(m[0]) != m.size()) {
            fail("a message of " + std::to_string(m.size()) + " bytes is not one ITCH message");
            return;
        }
        const uint8_t* p = m.data();
        const uint16_t locate = readU16BE(p + 1);
        if (p[0] == ITCH_MT_SYSTEM_EVENT) {
            events_.push_back(static_cast<char>(p[11]));
            if (p[11] == static_cast<uint8_t>(ITCH_SE_START_OF_MESSAGES)) {
                books_.clear();
                lossOpen_ = false;
                resynced_.clear();
            } else if (p[11] == static_cast<uint8_t>(ITCH_SE_RESYNC) && locate > 0) {
                books_.erase(locate - 1);
                resynced_.insert(locate - 1);
                ++resyncs_;
            }
            return;
        }
        if (locate == 0) {
            fail("an '" + std::string(1, static_cast<char>(p[0])) + "' at stock locate 0");
            return;
        }
        const SymbolId symbol = locate - 1;
        if (p[0] == ITCH_MT_TRADING_ACTION) {
            states_[symbol].push_back(static_cast<char>(p[19]));
            return;
        }
        if (lossOpen_ && !resynced_.count(symbol)) return;  // stale until its resync
        try {
            books_[symbol].applyMessage(p);
        } catch (const std::exception& e) {
            fail("symbol " + std::to_string(symbol) + ": " + e.what());
        }
    }

    // A hole is open below what has arrived: fetch it.
    void recoverIfBehind() {
        if (requestPort_ != 0) {
            requestIfBehind();
            return;
        }
        if (retransmitPort_ == 0) return;
        for (uint64_t from = mold_->nextExpectedSequence(); from <= highest_;
             from = mold_->nextExpectedSequence()) {
            const uint64_t want = std::min<uint64_t>(highest_ - from + 1, ITCH_RETRANSMIT_MAX_REPLAY);
            if (!recover(from, static_cast<uint16_t>(want))) return;  // the next datagram retries
            applyContiguous();
        }
    }

    // One UDP request for the front's hole, unless the same front was asked
    // for within the last 50 ms (the server throttles each source).
    void requestIfBehind() {
        const uint64_t from = mold_->nextExpectedSequence();
        if (from > highest_) return;
        const auto now = std::chrono::steady_clock::now();
        if (from == askedFrom_ && now - askedAt_ < std::chrono::milliseconds(50)) return;
        askedFrom_ = from;
        askedAt_ = now;
        uint8_t req[MOLD_HEADER_BYTES];   // the request is a header: session, seq, count
        moldWriteHeader(req, session_, from,
                        static_cast<uint16_t>(std::min<uint64_t>(highest_ - from + 1, 256)));
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(requestPort_);
        ::inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
        if (::sendto(reqFd_, req, sizeof(req), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to)) !=
            static_cast<ssize_t>(sizeof(req)))
            fail("re-request: sendto port " + std::to_string(requestPort_) + " failed");
    }

    // One SoupBinTCP connection: log in, ask for [from, from + count), and feed
    // each SequencedData packet back as a one-message MoldUDP64 packet. A held
    // range comes back whole and the connection stays open. A range the service
    // no longer holds comes back as the part it holds, the top of the range,
    // then End of Session: the numbers below that part are lost, and are fed as
    // empty placeholders so the front can pass them. False when nothing moved.
    bool recover(uint64_t from, uint16_t count) {
        const Fetched f = fetchRange(retransmitPort_, from, count);
        if (!f.connected && onSession_) return false;   // that primary is gone; so is its session
        if (!f.connected) return fail("retransmission: cannot connect to port " +
                                      std::to_string(retransmitPort_));
        if (f.rejected) fail("retransmission: login rejected");
        const uint64_t held = f.ended ? from + count - f.messages.size() : from;
        for (uint64_t seq = from; seq < held; ++seq) feedRecovered(seq, nullptr, 0);
        for (size_t k = 0; k < f.messages.size(); ++k) {
            if (feedRecovered(held + k, f.messages[k].data(), f.messages[k].size())) ++recovered_;
        }
        return held > from || !f.messages.empty();
    }

    // Log in to a SoupBinTCP service on `port` with the current session, send
    // `request` (an 11-byte 'R', or nothing for the snapshot service), and read
    // Sequenced Data until End of Session, `count` payloads (0: no limit), a
    // close or a 1 s silence.
    static Fetched fetch(uint16_t port, const uint8_t* request, size_t count = 0) {
        Fetched f;
        const int fd = connectLoopback(port);
        if (fd < 0) return f;
        f.connected = true;
        uint8_t out[3 + SOUP_SIZE_LOGIN_REQUEST_PAYLOAD + 3 + ITCH_RETRANSMIT_REQUEST_BYTES];
        size_t n = soupWriteLoginRequest(out, "", "", "", 0);  // blank session = the current one
        if (request)
            n += soupWriteEnvelope(out + n, SOUP_PT_UNSEQUENCED_DATA, request,
                                   ITCH_RETRANSMIT_REQUEST_BYTES);
        bool done = ::send(fd, out, n, MSG_NOSIGNAL) != static_cast<ssize_t>(n);
        SoupBinTcpFramer framer;
        framer.setOnPacket([&](const SoupPacket& pkt) {
            if (pkt.type == SOUP_PT_LOGIN_REJECTED) {
                done = f.rejected = true;
            } else if (pkt.type == SOUP_PT_END_OF_SESSION) {
                done = f.ended = true;
            } else if (pkt.type == SOUP_PT_SEQUENCED_DATA) {
                f.messages.emplace_back(pkt.payload, pkt.payload + pkt.payloadLen);
                if (f.messages.size() == count) done = true;
            }
        });
        char buf[4096];
        while (!done) {
            const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
            if (r <= 0 || !framer.feed(buf, static_cast<size_t>(r))) break;  // timeout or close
        }
        ::close(fd);
        return f;
    }

    // True when the message was new to the subscriber.
    bool feedRecovered(uint64_t seq, const uint8_t* payload, size_t len) {
        std::vector<uint8_t> pkt(MOLD_HEADER_BYTES + 2 + len);
        moldWriteHeader(pkt.data(), session_, seq, 1);
        writeU16BE(pkt.data() + MOLD_HEADER_BYTES, static_cast<uint16_t>(len));
        if (len > 0) std::memcpy(pkt.data() + MOLD_HEADER_BYTES + 2, payload, len);
        const size_t before = pending_.size();
        mold_->feedPacket(pkt.data(), pkt.size());
        return pending_.size() > before;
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

    std::string session_;
    std::string base_;   // followTerms(): session_ without its term
    std::function<uint16_t(uint64_t)> onSession_;
    uint64_t sessionsTaken_{0};
    int fd_{-1};
    int fdB_{-1};
    int reqFd_{-1};
    uint16_t port_{0};
    uint16_t portB_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> listening_{true};
    std::thread thread_;

    mutable std::mutex mu_;  // everything below
    std::optional<MoldUDP64Subscriber> mold_{std::in_place};   // one per session
    std::map<uint64_t, std::vector<uint8_t>> pending_;  // delivered, not yet applied
    std::map<SymbolId, ItchBookReplay> books_;
    std::map<SymbolId, std::vector<char>> states_;
    std::set<SymbolId> resynced_;  // since the last loss
    bool lossOpen_{false};         // a sequence was lost and no start of messages since
    std::vector<char> events_;
    std::vector<uint64_t> arrivals_;
    std::set<uint64_t> drop_;
    bool loseAlternately_{false};
    uint64_t lineDatagrams_[2]{};   // data datagrams seen per line, for loseAlternately()
    uint16_t retransmitPort_{0};
    uint16_t requestPort_{0};
    uint64_t askedFrom_{0};
    std::chrono::steady_clock::time_point askedAt_{};
    uint64_t heartbeats_{0};
    bool endOfSession_{false};
    char eventAtEnd_{'\0'};
    std::map<uint64_t, std::vector<uint8_t>> received_;  // applied, by sequence
    uint64_t highest_{0};  // the highest sequence known to exist
    uint64_t dropped_{0};
    uint64_t recovered_{0};
    uint64_t resyncs_{0};
    uint64_t lost_{0};
    std::string error_;
};

}  // namespace testing
}  // namespace OrderMatcher
