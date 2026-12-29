#pragma once

// ItchVenueFeed — the venue's ITCH 5.0 feed: one MoldUDP64 session, one
// sequence space, one packet journal and one UDP socket for every book, with an
// ItchPublisher per book (stock locate = symbol id + 1). It is the shared sequencer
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
// Stock locate 0 is ITCH's system-wide locate: venue-wide system events ('S'
// 'O', publishSystemEvent) carry it and no security does, so a book's locate
// is its symbol id + 1 (symbol 0 is locate 1) and symbol ids stop at 65534.
//
// The day's own system events ('S' 'S', 'Q', 'M', 'E') are worked out from the
// state changes the books' listeners hear (noteState, Rule 13.14), so each
// follows the messages of the change that caused it.
//
// The sequence survives a restart (P3-3, MD-7). With seqFile set, the file
// holds a reservation R: no number at or above R has been sent. Before the
// feed sends number R it makes R + seqReserveBlock durable (write, fsync,
// rename, directory fsync) — one durable write per block, not per message,
// because the feed runs on the gateway's event thread, which also acks
// orders. start() continues from the file's R, and an orderly stop() records
// the exact next number, so an orderly restart leaves no gap and a crash skips
// fewer than a block (a gap the restarted journal answers as unavailable). A
// number is never reused: a reused number would carry a different message and
// subscribers would drop it as a duplicate, silently. A missing file is a
// first boot (sequence 1); a file that cannot be read, is not in this format
// or names another session makes start() fail: never a silent restart at 1.
// Remove the file to begin a new session at 1. A reservation that cannot be
// made durable halts the feed before the packet that needed it: nothing more
// is sent until a restart (halted(), haltReason()).
//
// With retransmit set, the feed runs an ItchRetransmissionService on its own
// journal (the last retransmitCapacity messages), listening on
// retransmitBind:retransmitPort (loopback and an ephemeral port by default),
// so a subscriber that misses a range re-requests it over SoupBinTCP. With
// retransmitStoreFile set (it needs seqFile), the journal is that file: every
// message the session sent, across restarts (MoldPacketJournal.h). start()
// fails, naming the file, on another session's store or a corrupt one; a write
// that fails later stops the store, not the feed.
//
// With snapshot set, every message sent is also applied to an ItchBookMirror
// (the books a subscriber that saw every message holds, built from those
// messages only: MD-9), and an ItchSnapshotService on snapshotBind:snapshotPort
// gives a late joiner that book and the sequence number to resume the live
// feed from (MatchingRules Rule 13.11).
//
// With moldRequest set, the feed also runs the standard MoldUDP64 re-request server
// (MoldRequestServer.h) on the same journal, on moldRequestBind:moldRequestPort
// (loopback and an ephemeral port by default): an off-the-shelf client sends
// it a 20-byte request over UDP and gets ordinary downstream packets back.
//
// Datagrams (Rules 13.9, 13.10): messages share the open datagram, which goes
// out when the next message would not fit the MTU, at tick(), with a system
// event, at the start of day's end and at stop(). A message is journaled when
// it is numbered, so a re-request can return it before its live datagram
// leaves (the subscriber drops the later copy as a duplicate) — except with a
// store, which writes a datagram's messages in one write(2) immediately before
// it leaves (setBeforeSend), so a pending number is not yet available there
// and a stored one was never sent ahead of its record. tick() also
// sends a heartbeat after heartbeatIntervalNs with nothing sent, and stop()
// ends with End of Session.

#include "DurableFile.h"
#include "EventListener.h"
#include "ItchBookMirror.h"
#include "ItchProtocol.h"
#include "ItchPublisher.h"
#include "ItchRetransmissionService.h"
#include "ItchSnapshotService.h"
#include "ItchUdpTransport.h"
#include "MoldPacketJournal.h"
#include "MoldRequestServer.h"
#include "OrderBook.h"
#include "StructuredLog.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace OrderMatcher {

struct ItchVenueFeedConfig {
    std::string session;                        // MoldUDP64 session, <= 10 chars
    std::string destIp;                         // multicast group (or unicast)
    uint16_t    destPort = 0;
    uint8_t     ttl = 1;                        // multicast TTL
    std::string interfaceIp;                    // multicast leaves by this address; empty = routed
    std::string destIpB;                        // line B: a second copy of every datagram; empty = none
    uint16_t    destPortB = 0;
    std::string interfaceIpB;
    std::string seqFile;                        // sequence reservation; empty = none
    uint64_t    seqReserveBlock = 65536;        // numbers reserved per durable write, >= 1
    size_t      retransmitCapacity = 1 << 16;   // journal entries kept for re-requests
    bool        retransmit = false;             // run the re-request service
    std::string retransmitBind = "127.0.0.1";
    uint16_t    retransmitPort = 0;             // 0 = ephemeral
    std::string retransmitStoreFile;            // every message on disk; empty = memory only
    bool        snapshot = false;               // run the snapshot service (late joiners)
    std::string snapshotBind = "127.0.0.1";
    uint16_t    snapshotPort = 0;               // 0 = ephemeral
    bool        moldRequest = false;            // run the UDP MoldUDP64 re-request server
    std::string moldRequestBind = "127.0.0.1";
    uint16_t    moldRequestPort = 0;            // 0 = ephemeral
    uint64_t    heartbeatIntervalNs = 1'000'000'000;  // idle time before tick() heartbeats; 0 = never
};

class ItchVenueFeed {
public:
    explicit ItchVenueFeed(ItchVenueFeedConfig cfg)
        : cfg_(std::move(cfg)), journal_(cfg_.retransmitCapacity), udp_(cfg_.session) {}

    ~ItchVenueFeed() { stop(); }

    ItchVenueFeed(const ItchVenueFeed&)            = delete;
    ItchVenueFeed& operator=(const ItchVenueFeed&) = delete;

    // Before start(). Sets the book's MD-8 field limits (ItchPublisher does).
    // Throws std::invalid_argument for a symbol already added or one whose
    // locate (symbol id + 1) ITCH's 16-bit stock locate cannot carry: two
    // books on one locate would merge on the wire.
    void addBook(OrderBook& book) {
        const SymbolId symbol = book.getSymbolId();
        if (started_) throw std::logic_error("ITCH feed: addBook after start");
        if (symbol >= UINT16_MAX)
            throw std::invalid_argument("ITCH feed: symbol " + std::to_string(symbol) +
                                        " does not fit the 16-bit stock locate (symbol + 1)");
        if (books_.count(symbol))
            throw std::invalid_argument("ITCH feed: symbol " + std::to_string(symbol) +
                                        " added twice");
        books_.emplace(symbol, std::make_unique<BookPublisher>(*this, book));
    }

    bool start(std::string& error) {
        if (started_) {
            error = "ITCH feed already started";
            return false;
        }
        if (!cfg_.seqFile.empty()) {
            if (cfg_.seqReserveBlock < 1) {
                error = "ITCH feed: seqReserveBlock must be at least 1";
                return false;
            }
            uint64_t next = 1;
            // The first block is reserved at once, so a path that cannot be
            // written fails here rather than halting the feed later.
            if (!loadSeq(next, resumed_, error) || !reserveFrom(next, error)) return false;
            udp_.setNextSequence(next);
        }
        if (!cfg_.retransmitStoreFile.empty() && !openStore(error)) return false;
        udp_.setInterface(cfg_.interfaceIp);
        if (!cfg_.destIpB.empty()) udp_.setLineB(cfg_.destIpB, cfg_.destPortB, cfg_.interfaceIpB);
        if (!udp_.start(cfg_.destIp, cfg_.destPort, cfg_.ttl)) {
            const auto line = [](const std::string& ip, uint16_t port, const std::string& from) {
                return ip + ":" + std::to_string(port) + (from.empty() ? "" : " from " + from);
            };
            return abandonStart(error, "ITCH feed: cannot open UDP toward " +
                                           line(cfg_.destIp, cfg_.destPort, cfg_.interfaceIp) +
                                           (cfg_.destIpB.empty() ? "" : " and " +
                                            line(cfg_.destIpB, cfg_.destPortB, cfg_.interfaceIpB)) +
                                           ": " + std::strerror(errno));
        }
        if (cfg_.retransmit) {
            retransmit_ = std::make_unique<ItchRetransmissionService>(journal_, cfg_.session);
            retransmit_->setBindAddress(cfg_.retransmitBind);
            if (!retransmit_->start(cfg_.retransmitPort)) {
                return abandonStart(error, "ITCH feed: the re-request service cannot listen on " +
                                               cfg_.retransmitBind + ":" +
                                               std::to_string(cfg_.retransmitPort));
            }
        }
        if (cfg_.moldRequest) {
            moldRequest_ = std::make_unique<MoldRequestServer>(journal_, cfg_.session);
            moldRequest_->setBindAddress(cfg_.moldRequestBind);
            if (!moldRequest_->start(cfg_.moldRequestPort)) {
                return abandonStart(error, "ITCH feed: the MoldUDP64 re-request server cannot bind " +
                                               cfg_.moldRequestBind + ":" +
                                               std::to_string(cfg_.moldRequestPort));
            }
        }
        if (cfg_.snapshot) {
            mirror_.reset(udp_.nextSequence());
            snapshot_ = std::make_unique<ItchSnapshotService>(mirror_, cfg_.session);
            snapshot_->setBindAddress(cfg_.snapshotBind);
            if (!snapshot_->start(cfg_.snapshotPort)) {
                return abandonStart(error, "ITCH feed: the snapshot service cannot listen on " +
                                               cfg_.snapshotBind + ":" +
                                               std::to_string(cfg_.snapshotPort));
            }
        }
        started_ = true;
        return true;
    }

    // The listener for one book's events. Throws std::out_of_range for a
    // symbol never added.
    EventListener& listener(SymbolId symbol) { return *books_.at(symbol); }

    // 'S' 'O' (start of messages), then per snapshot, in the given order: 'R'
    // directory, 'H' with the snapshot's state, and an 'A' per snapshot entry.
    // Last, if a session has begun, the one code that says where the day
    // stands: 'S', 'Q' or 'E'.
    // When start() continued an existing sequence (a restart), each symbol's
    // 'R' is followed by that symbol's MD-9 resync instead — 'S' resync, a 'D'
    // for nothing (the feed has announced nothing yet), 'H', the 'A's — so a
    // subscriber still holding the book from before the restart clears it
    // rather than adding the same orders twice.
    // Exactly one snapshot per book, and every entry within ITCH's 32-bit price
    // and shares fields (MD-8): the book enforces those at admission, but
    // replay does not re-judge them, so a journal written without the limits
    // can leave an order the wire would cut short. Fails, publishing nothing,
    // with the first offending order named, so the binary can refuse to boot
    // rather than publish a wrong book.
    bool publishStartOfDay(const std::vector<BookSnapshotEvent>& snapshots,
                           std::string& error) {
        if (!started_) {
            error = "ITCH feed: start of day before start";
            return false;
        }
        if (!checkStartOfDay(snapshots, error)) return false;
        const char dayCode = seedDay(snapshots);
        publishSystemEvent(ITCH_SE_START_OF_MESSAGES);
        for (const BookSnapshotEvent& s : snapshots) {
            BookPublisher& pub = *books_.at(s.symbolId);
            pub.publishStockDirectory();
            if (resumed_) {
                pub.onBookSnapshot(s);
                continue;
            }
            pub.publishTradingAction(s.state);
            for (const auto& o : s.orders) {
                pub.onBookVisible({BookVisibleUpdate::Action::Rest, o.orderId, o.side,
                                   o.price, o.displayed, s.timestamp, 0});
            }
        }
        if (dayCode) publishSystemEvent(dayCode);
        udp_.flush();   // the start of day is on the wire before anything else runs
        return true;
    }

    // A venue-wide 'S' (stock locate 0), sent at once with whatever was
    // pending before it.
    void publishSystemEvent(char code) {
        uint8_t buf[ITCH_SIZE_SYSTEM_EVENT];
        publishFrame({reinterpret_cast<const char*>(buf),
                      encodeSystemEvent(buf, 0, tracking_++, itchTimeOfDayNs(), code)});
        if (started_) udp_.flush();
    }

    // Sends the open datagram, so no message waits longer than one call, and
    // when nothing has gone out for heartbeatIntervalNs, a MoldUDP64 heartbeat
    // carrying the next number: a subscriber that lost the last datagram
    // before a quiet spell learns of the gap from it. The binary calls tick()
    // once per pass of the gateway's event loop (at least every 10 ms), on the
    // publishing thread. A halted feed sends neither.
    void tick() {
        tick(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count()));
    }
    // `nowNs`: any monotonic clock (tests pass their own), never 0.
    void tick(uint64_t nowNs) {
        if (!started_ || halted()) return;
        udp_.flush();
        const uint64_t sent = udp_.datagramsSent() + udp_.sendFailures();
        if (sent != datagramsAtTick_ || lastSendNs_ == 0) {   // something went out
            datagramsAtTick_ = sent;
            lastSendNs_ = nowNs;
            return;
        }
        if (cfg_.heartbeatIntervalNs == 0 || nowNs - lastSendNs_ < cfg_.heartbeatIntervalNs) return;
        udp_.sendHeartbeat();
        heartbeatsSent_.fetch_add(1, std::memory_order_relaxed);
        datagramsAtTick_ = udp_.datagramsSent() + udp_.sendFailures();
        lastSendNs_ = nowNs;
    }

    // The publishing thread gives the feed up; the next publish, on whichever
    // thread, claims it. See the header comment.
    void releasePublishThread() { udp_.releasePublishThread(); }

    // Sends what is pending, then MoldUDP64 End of Session (unless halted).
    // Call it once the publishing thread has stopped publishing: stop() takes
    // the publisher over (releasePublishThread).
    void stop() {
        if (!started_) return;
        snapshot_.reset();
        retransmit_.reset();
        moldRequest_.reset();
        udp_.releasePublishThread();
        if (!halted()) udp_.sendEndOfSession();
        udp_.stop();
        started_ = false;
        // The exact next number, so an orderly restart leaves no gap. A halted
        // feed keeps its last reservation; a failure here leaves the
        // reservation, which is still safe.
        std::string error;
        if (!cfg_.seqFile.empty() && !halted() && !storeSeq(udp_.nextSequence(), error)) {
            obSink().log(obEvent("itch_feed_seq_not_recorded", LogSeverity::Warn).kv("reason", error));
        }
        journal_.closeStore();   // after the last message stop() publishes
    }

    // Messages numbered and journaled; the last few may still be in the open
    // datagram until the next tick().
    uint64_t messagesSent()  const { return messagesSent_.load(std::memory_order_relaxed); }
    // Every datagram, heartbeats and End of Session included.
    uint64_t datagramsSent() const { return udp_.datagramsSent(); }
    // Datagrams the kernel refused, and the same two for line B.
    uint64_t sendFailures() const { return udp_.sendFailures(); }
    uint64_t datagramsSentB() const { return udp_.datagramsSentB(); }
    uint64_t sendFailuresB() const { return udp_.sendFailuresB(); }
    uint64_t heartbeatsSent() const { return heartbeatsSent_.load(std::memory_order_relaxed); }
    uint64_t resyncs() const {
        uint64_t n = 0;
        for (const auto& [symbol, pub] : books_) n += pub->resyncsEmitted();
        return n;
    }
    // The number the next message will carry. Messages below it may still be
    // in the open datagram (pending) until the next tick().
    uint64_t nextSequence() const { return udp_.nextSequence() + udp_.pendingCount(); }
    MoldPacketJournal& journal() { return journal_; }
    // The re-request service's bound port; 0 when it is not running.
    uint16_t retransmitPort() const { return retransmit_ ? retransmit_->boundPort() : 0; }
    // The snapshot service's bound port and snapshots served; 0 when it is not running.
    uint16_t snapshotPort() const { return snapshot_ ? snapshot_->boundPort() : 0; }
    uint64_t snapshotsServed() const { return snapshot_ ? snapshot_->snapshotsServed() : 0; }
    // The UDP re-request server, for its port and counters; null when it is
    // not running.
    const MoldRequestServer* moldRequestServer() const { return moldRequest_.get(); }
    uint64_t seqPersists() const { return seqPersists_.load(std::memory_order_relaxed); }
    bool halted() const { return halted_.load(std::memory_order_relaxed); }
    // Publishing thread only.
    const std::string& haltReason() const { return haltReason_; }

private:
    // One book's publisher, which also tells the feed where the book's session
    // stands, after the messages that say so.
    class BookPublisher final : public ItchPublisher {
    public:
        BookPublisher(ItchVenueFeed& feed, OrderBook& book)
            : ItchPublisher(book, [&feed](std::string_view f) { feed.publishFrame(f); }), feed_(feed) {}
        void onTradingState(const TradingStateUpdate& u) override {
            ItchPublisher::onTradingState(u);
            feed_.noteState(*this, u.state);
        }
        void onBookSnapshot(const BookSnapshotEvent& s) override {
            ItchPublisher::onBookSnapshot(s);
            if (s.session) feed_.noteState(*this, *s.session);
        }
        bool closed = false;   // its session has ended and no later one begun

    private:
        ItchVenueFeed& feed_;
    };

    // The venue's day (Rule 13.14): it begins with the first book to enter its
    // pre-open, the market opens with the first book to leave it, and both end
    // with the last book to close. First and last, so a book that is halted
    // over the open delays nothing.
    enum class Day : uint8_t { None, System, Market, Closed };

    void noteState(BookPublisher& book, TradingState state) {
        const bool wasClosed = book.closed;
        switch (state) {
        case TradingState::Halted:
            return;   // a pause: the session stands where it stood
        case TradingState::PreOpen:
            book.closed = false;
            // From Market only when the book closed: a day some other book
            // never ended does not hide the next one.
            if (day_ == Day::System || (day_ == Day::Market && !wasClosed)) return;
            day_ = Day::System;
            publishSystemEvent(ITCH_SE_START_OF_SYSTEM);
            return;
        case TradingState::PostClose:
            book.closed = true;
            if (day_ == Day::Closed || !allClosed()) return;
            day_ = Day::Closed;
            publishSystemEvent(ITCH_SE_END_OF_MARKET);
            publishSystemEvent(ITCH_SE_END_OF_SYSTEM);
            return;
        case TradingState::Continuous:
            if (day_ != Day::System) return;   // already open, or no session yet
            day_ = Day::Market;
            publishSystemEvent(ITCH_SE_START_OF_MARKET);
            return;
        case TradingState::AuctionOpen:
        case TradingState::AuctionClose:
        case TradingState::VolatilityAuction:
            return;   // within the pre-open, or within the market's hours
        }
    }

    bool allClosed() const {
        for (const auto& [symbol, book] : books_)
            if (!book->closed) return false;
        return true;
    }

    // The day as the start-of-day books have it, and the code that says it (0:
    // no session has begun). An AuctionOpen counts as before the open.
    char seedDay(const std::vector<BookSnapshotEvent>& snapshots) {
        bool system = false, market = false;
        for (const BookSnapshotEvent& s : snapshots) {
            books_.at(s.symbolId)->closed = s.session == TradingState::PostClose;
            if (!s.session || s.session == TradingState::PostClose) continue;
            (s.session == TradingState::PreOpen || s.session == TradingState::AuctionOpen ? system
                                                                                          : market) = true;
        }
        if (market) return day_ = Day::Market, ITCH_SE_START_OF_MARKET;
        if (system) return day_ = Day::System, ITCH_SE_START_OF_SYSTEM;
        if (!snapshots.empty() && allClosed()) return day_ = Day::Closed, ITCH_SE_END_OF_SYSTEM;
        return 0;
    }

    // Undo a start() that failed part way: every service, the socket and the
    // store, whichever of them it had opened (each tolerates never having
    // started). Returns false so a failure path is one line.
    bool abandonStart(std::string& error, std::string why) {
        snapshot_.reset();
        moldRequest_.reset();
        retransmit_.reset();
        udp_.stop();
        journal_.closeStore();
        error = std::move(why);
        return false;
    }

    // The store continues the sequence the seq file continues: without one a
    // restart begins again at 1 and would send the store's numbers twice.
    bool openStore(std::string& error) {
        if (cfg_.seqFile.empty()) {
            error = "ITCH feed: retransmitStoreFile needs seqFile; without it a restart "
                    "sends the stored numbers again";
            return false;
        }
        if (!journal_.openStore(cfg_.retransmitStoreFile, cfg_.session, udp_.nextSequence(), error)) {
            error = "ITCH feed: " + error;
            return false;
        }
        // One write(2) per datagram, before it leaves: whatever sends it.
        udp_.setBeforeSend([this] { journal_.flushStore(); });
        return true;
    }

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
            for (const auto& o : s.orders) {
                if (o.price >= 0 && static_cast<uint64_t>(o.price) <= UINT32_MAX &&
                    o.displayed <= UINT32_MAX) {
                    continue;
                }
                error = "ITCH feed: symbol " + std::to_string(s.symbolId) + " order " +
                        std::to_string(o.orderId) + " (price " + std::to_string(o.price) +
                        ", shares " + std::to_string(o.displayed) +
                        ") does not fit ITCH's 32-bit price and shares fields (MD-8)";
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

    // The flush policy, in one place. Each ITCH message is numbered and
    // journaled under that number when it is published, only under a durable
    // reservation, and joins the open datagram, which goes out when the next
    // message would not fit within the MTU, at the next tick(), with a system
    // event, at the start of day's end or at stop(). A reservation that cannot
    // be made durable sends the open datagram (every number in it is covered)
    // and halts before the number it could not cover.
    void publishFrame(std::string_view frame) {
        if (!started_ || halted()) return;
        const uint64_t seq = nextSequence();
        if (!cfg_.seqFile.empty() && seq >= reserved_ && !reserveFrom(seq, haltReason_)) {
            udp_.flush();
            halted_.store(true, std::memory_order_relaxed);
            obSink().log(obEvent("itch_feed_halted", LogSeverity::Error).kv("reason", haltReason_));
            return;
        }
        const auto len = static_cast<uint16_t>(frame.size());
        udp_.publish(frame.data(), len);   // sends the open datagram first if this would not fit
        journal_.record(seq, frame.data(), len);
        if (cfg_.snapshot) mirror_.apply(seq, reinterpret_cast<const uint8_t*>(frame.data()), len);
        messagesSent_.fetch_add(1, std::memory_order_relaxed);
    }

    // Durably reserve [from, from + seqReserveBlock).
    bool reserveFrom(uint64_t from, std::string& error) {
        if (cfg_.seqReserveBlock > UINT64_MAX - from) {
            error = seqFileError("the sequence space is exhausted");
            return false;
        }
        if (!storeSeq(from + cfg_.seqReserveBlock, error)) return false;
        reserved_ = from + cfg_.seqReserveBlock;
        return true;
    }

    std::string seqFileError(const char* what, int err = 0) const {
        std::string e = "ITCH feed: sequence file " + cfg_.seqFile + ": " + what;
        return err ? e + ": " + std::strerror(err) : e;
    }

    std::string seqLine(uint64_t next) const {
        return "itch-seq v1 session=" + cfg_.session + " next=" + std::to_string(next) + "\n";
    }

    // The persisted reservation into `next`, `existed` whether there was a
    // file; 1 and false when there is none.
    bool loadSeq(uint64_t& next, bool& existed, std::string& error) const {
        const int fd = ::open(cfg_.seqFile.c_str(), O_RDONLY);
        existed = fd >= 0;
        if (fd < 0 && errno == ENOENT) return true;
        if (fd < 0) return (error = seqFileError("cannot open", errno)), false;
        char buf[256];
        const ssize_t n = ::read(fd, buf, sizeof buf);
        const int err = errno;
        ::close(fd);
        if (n < 0) return (error = seqFileError("cannot read", err)), false;
        const std::string text(buf, static_cast<size_t>(n));
        const std::string head = "itch-seq v1 session=";
        const size_t at = text.rfind(" next=");
        if (text.compare(0, head.size(), head) != 0 || at == std::string::npos || at < head.size())
            return (error = seqFileError("is not a sequence file")), false;
        const std::string session = text.substr(head.size(), at - head.size());
        if (session != cfg_.session)
            return (error = seqFileError(("belongs to session " + session + ", not " +
                                          cfg_.session + "; remove it to start this session at 1")
                                             .c_str())),
                   false;
        const std::string digits = text.substr(at + 6, text.size() - at - 7);
        const bool ok = !digits.empty() && digits.size() <= 19 &&
                        digits.find_first_not_of("0123456789") == std::string::npos &&
                        text.back() == '\n';
        next = ok ? std::stoull(digits) : 0;
        if (next == 0 || seqLine(next) != text)
            return (error = seqFileError("is corrupt")), false;
        return true;
    }

    // Make `next` the durable reservation: a new file, synced, renamed over the
    // old one, and the directory synced (the rename is a directory change).
    bool storeSeq(uint64_t next, std::string& error) const {
        seqPersists_.fetch_add(1, std::memory_order_relaxed);
        if (const char* what = replaceFileDurably(cfg_.seqFile, seqLine(next)))
            return (error = seqFileError(what, errno)), false;
        return true;
    }

    ItchVenueFeedConfig    cfg_;
    MoldPacketJournal      journal_;
    ItchUdpPublisher       udp_;
    std::unique_ptr<ItchRetransmissionService> retransmit_;   // reads journal_
    ItchBookMirror         mirror_;                            // fed only with cfg_.snapshot
    std::unique_ptr<ItchSnapshotService> snapshot_;           // reads mirror_
    std::unique_ptr<MoldRequestServer> moldRequest_;          // reads journal_
    bool                   started_{false};
    uint16_t               tracking_{0};   // venue-wide messages' tracking number
    std::atomic<uint64_t>  messagesSent_{0};
    std::atomic<uint64_t>  heartbeatsSent_{0};
    uint64_t               lastSendNs_{0};        // tick()'s clock when a datagram last went out
    uint64_t               datagramsAtTick_{0};   // datagrams (sent or refused) at that tick
    std::atomic<bool>      halted_{false};
    mutable std::atomic<uint64_t> seqPersists_{0};
    uint64_t               reserved_{0};   // first number the file does not cover
    bool                   resumed_{false};  // start() continued an existing sequence
    std::string            haltReason_;
    Day                    day_{Day::None};   // publishing thread only
    // Last, so the publishers (whose sinks call publishFrame) go first.
    std::map<SymbolId, std::unique_ptr<BookPublisher>> books_;
};

}  // namespace OrderMatcher
