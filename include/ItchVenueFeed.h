#pragma once

// ItchVenueFeed — the venue's ITCH 5.0 feed: one MoldUDP64 session, one
// sequence space, one packet journal and one UDP socket for every book, with an
// ItchPublisher per book (stock locate = symbol id). It is the shared sequencer
// the group-topology note in ItchUdpTransport.h asks for: every symbol on one
// group under one counter, so a subscriber holds one next-expected sequence for
// the whole venue. (ItchMarketDataFeed remains the one-book stack.)
//
// Threading: ONE thread. Every method, and every event the listeners hear,
// runs on the thread that publishes. In OrderEngine that is the gateway's event
// thread, with listener(symbol) installed as each book's downstream listener
// there — never as a listener on the book itself, which would publish events
// the journal may still refuse. The publishers stay in sync mode and resync
// only from delivered BookSnapshotEvents (MD-9 in ItchPublisher.h). Setup may
// run on another thread: start() and publishStartOfDay() on main, then
// releasePublishThread() before the event thread publishes (MoldUDP64Publisher
// asserts one publishing thread in debug builds). The counters are atomics and
// can be read from anywhere; nextSequence() only on the publishing thread.
//
// Stock locate 0 is ITCH's system-wide locate, and venue-wide system events
// ('S' 'O', publishSystemEvent) carry it. Symbol 0's messages carry it too,
// because locate = symbol id; tell them apart by message type ('S' is
// venue-wide except the MD-9 resync marker, which is per book).

#include "EventListener.h"
#include "ItchProtocol.h"
#include "ItchPublisher.h"
#include "ItchUdpTransport.h"
#include "MoldPacketJournal.h"
#include "OrderBook.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace OrderMatcher {

struct ItchVenueFeedConfig {
    std::string session;                        // MoldUDP64 session, <= 10 chars
    std::string destIp;                         // multicast group (or unicast)
    uint16_t    destPort = 0;
    uint8_t     ttl = 1;                        // multicast TTL
    std::string seqFile;                        // sequence high-water; empty = none
    size_t      retransmitCapacity = 1 << 16;   // journal entries kept for re-requests
    bool        retransmit = false;             // run the re-request service
    std::string retransmitBind = "127.0.0.1";
    uint16_t    retransmitPort = 0;             // 0 = ephemeral
};

class ItchVenueFeed {
public:
    explicit ItchVenueFeed(ItchVenueFeedConfig cfg)
        : cfg_(std::move(cfg)), journal_(cfg_.retransmitCapacity), udp_(cfg_.session) {}

    ~ItchVenueFeed() { stop(); }

    ItchVenueFeed(const ItchVenueFeed&)            = delete;
    ItchVenueFeed& operator=(const ItchVenueFeed&) = delete;

    // Before start(). Sets the book's MD-8 field limits (ItchPublisher does).
    // Throws std::invalid_argument for a symbol already added or one ITCH's
    // 16-bit stock locate cannot carry: two books on one locate would merge on
    // the wire.
    void addBook(OrderBook& book) {
        const SymbolId symbol = book.getSymbolId();
        if (started_) throw std::logic_error("ITCH feed: addBook after start");
        if (symbol > UINT16_MAX)
            throw std::invalid_argument("ITCH feed: symbol " + std::to_string(symbol) +
                                        " does not fit the 16-bit stock locate");
        if (books_.count(symbol))
            throw std::invalid_argument("ITCH feed: symbol " + std::to_string(symbol) +
                                        " added twice");
        books_.emplace(symbol, std::make_unique<ItchPublisher>(
                                   book, [this](std::string_view f) { publishFrame(f); }));
    }

    bool start(std::string& error) {
        if (started_) {
            error = "ITCH feed already started";
            return false;
        }
        if (!udp_.start(cfg_.destIp, cfg_.destPort, cfg_.ttl)) {
            error = "ITCH feed: cannot open UDP toward " + cfg_.destIp + ":" +
                    std::to_string(cfg_.destPort);
            return false;
        }
        started_ = true;
        return true;
    }

    // The listener for one book's events. Throws std::out_of_range for a
    // symbol never added.
    EventListener& listener(SymbolId symbol) { return *books_.at(symbol); }

    // 'S' 'O' (start of messages), then per snapshot, in the given order: 'R'
    // directory, 'H' with the snapshot's state, and an 'A' per snapshot entry.
    // Exactly one snapshot per book. Fails, publishing nothing, otherwise.
    bool publishStartOfDay(const std::vector<BookSnapshotEvent>& snapshots,
                           std::string& error) {
        if (!started_) {
            error = "ITCH feed: start of day before start";
            return false;
        }
        if (!checkStartOfDay(snapshots, error)) return false;
        publishSystemEvent(ITCH_SE_START_OF_MESSAGES);
        for (const BookSnapshotEvent& s : snapshots) {
            ItchPublisher& pub = *books_.at(s.symbolId);
            pub.publishStockDirectory();
            pub.publishTradingAction(s.state);
            for (const auto& o : s.orders) {
                pub.onBookVisible({BookVisibleUpdate::Action::Rest, o.orderId, o.side,
                                   o.price, o.displayed, s.timestamp, 0});
            }
        }
        return true;
    }

    // A venue-wide 'S' (stock locate 0).
    void publishSystemEvent(char code) {
        uint8_t buf[ITCH_SIZE_SYSTEM_EVENT];
        publishFrame({reinterpret_cast<const char*>(buf),
                      encodeSystemEvent(buf, 0, tracking_++, itchTimeOfDayNs(), code)});
    }

    // The publishing thread gives the feed up; the next publish, on whichever
    // thread, claims it. See the header comment.
    void releasePublishThread() { udp_.releasePublishThread(); }

    void stop() {
        if (!started_) return;
        udp_.stop();
        started_ = false;
    }

    uint64_t messagesSent()  const { return messagesSent_.load(std::memory_order_relaxed); }
    uint64_t datagramsSent() const { return udp_.datagramsSent(); }
    uint64_t resyncs() const {
        uint64_t n = 0;
        for (const auto& [symbol, pub] : books_) n += pub->resyncsEmitted();
        return n;
    }
    uint64_t nextSequence() const { return udp_.nextSequence(); }
    MoldPacketJournal& journal() { return journal_; }

private:
    bool checkStartOfDay(const std::vector<BookSnapshotEvent>& snapshots,
                         std::string& error) const {
        std::map<SymbolId, int> seen;
        for (const BookSnapshotEvent& s : snapshots) {
            if (!books_.count(s.symbolId)) {
                error = "ITCH feed: start-of-day snapshot for symbol " +
                        std::to_string(s.symbolId) + ", which has no book";
                return false;
            }
            if (++seen[s.symbolId] > 1) {
                error = "ITCH feed: two start-of-day snapshots for symbol " +
                        std::to_string(s.symbolId);
                return false;
            }
        }
        for (const auto& [symbol, pub] : books_) {
            if (!seen.count(symbol)) {
                error = "ITCH feed: no start-of-day snapshot for symbol " +
                        std::to_string(symbol);
                return false;
            }
        }
        return true;
    }

    // The flush policy, in one place: every ITCH message is its own MoldUDP64
    // packet, journaled under its sequence number for re-requests.
    // ponytail: one message per datagram; batch here when the feed's packet
    // rate matters.
    void publishFrame(std::string_view frame) {
        if (!started_) return;
        const auto len = static_cast<uint16_t>(frame.size());
        const uint64_t seq = udp_.publish(frame.data(), len);
        journal_.record(seq, frame.data(), len);
        udp_.flush();
        messagesSent_.fetch_add(1, std::memory_order_relaxed);
    }

    ItchVenueFeedConfig    cfg_;
    MoldPacketJournal      journal_;
    ItchUdpPublisher       udp_;
    bool                   started_{false};
    uint16_t               tracking_{0};   // venue-wide messages' tracking number
    std::atomic<uint64_t>  messagesSent_{0};
    // Last, so the publishers (whose sinks call publishFrame) go first.
    std::map<SymbolId, std::unique_ptr<ItchPublisher>> books_;
};

}  // namespace OrderMatcher
