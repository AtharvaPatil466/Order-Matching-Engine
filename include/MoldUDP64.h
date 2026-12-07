#pragma once

// MoldUDP64 — Nasdaq's UDP multicast wrapper for ITCH-style market data. One
// datagram = one packet carrying an ordered batch of application messages, with
// a header giving the session (detect venue restart), the sequence number of
// the FIRST message (subscribers track next-expected; a gap triggers
// re-request), and the message count (batching for throughput).
//
// Wire format (network byte order):
//   Session          [10 bytes ASCII, space-padded]
//   SequenceNumber   [8 bytes uint64 BE]
//   MessageCount     [2 bytes uint16 BE]
//   then N × { MessageLength [2 bytes uint16 BE] + MessageData }
//
// Special MessageCount: 0 = heartbeat (no messages, ~1/s, distinguishes quiet
// market from partition); 0xFFFF = end-of-session (terminal).
//
// Gap recovery is not via multicast (UDP — gone is gone): subscribers request
// missing ranges from a separate SoupBinTCP-style Request Server. This codec
// produces the multicast frames only; the recovery channel is the caller's.

#include "WireBytes.h"  // readU16BE, readU32BE, writeU16BE, writeU64BE, writeFixedAscii

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace OrderMatcher {

constexpr size_t   MOLD_SESSION_BYTES   = 10;
constexpr size_t   MOLD_HEADER_BYTES    = MOLD_SESSION_BYTES + 8 + 2;  // 20
constexpr uint16_t MOLD_HEARTBEAT       = 0;
constexpr uint16_t MOLD_END_OF_SESSION  = 0xFFFF;

// Bound on packet size — the UDP payload, header included. The protocol is
// byte-addressable up to 64KB, but a datagram larger than the link MTU is
// IP-fragmented, and losing any fragment loses the packet. The default is the
// largest payload a 1500-byte Ethernet MTU carries whole: 1500 minus the
// 20-byte IPv4 and 8-byte UDP headers. (It was 1500, so every full packet
// went out as two fragments — MD-15.) Callers on other links override it.
constexpr size_t MOLD_DEFAULT_MTU = 1500 - 20 - 8;  // 1472

// ─── Header read/write ──────────────────────────────────────────────────────

inline void moldWriteHeader(uint8_t* out, std::string_view session,
                            uint64_t sequenceNumber, uint16_t messageCount) {
    writeFixedAscii(out, MOLD_SESSION_BYTES, session);
    writeU64BE(out + 10, sequenceNumber);
    writeU16BE(out + 18, messageCount);
}

struct MoldHeader {
    std::string session;
    uint64_t    sequenceNumber;
    uint16_t    messageCount;
};

inline bool moldReadHeader(const uint8_t* data, size_t len, MoldHeader& out) {
    if (len < MOLD_HEADER_BYTES) return false;
    // Trim trailing spaces from the session field.
    size_t end = MOLD_SESSION_BYTES;
    while (end > 0 && data[end - 1] == ' ') --end;
    out.session = std::string(reinterpret_cast<const char*>(data), end);
    out.sequenceNumber = readU64BE(data + 10);
    out.messageCount   = readU16BE(data + 18);
    return true;
}

// ─── Publisher ──────────────────────────────────────────────────────────────
// Accumulates application messages into a buffered batch, then flushes
// the batch as a single MoldUDP64 packet via the sink callback. Three
// flush triggers: batched-size threshold, explicit flush(), or special
// packets (heartbeat / end-of-session).
//
// ONE PUBLISHER INSTANCE, ONE PUBLISHING THREAD. The sequence counter is a
// plain uint64_t and the batch buffers are plain vectors; nothing here is
// synchronised. Debug builds enforce the rule — see assertPublishThread()
// and the note on nextSeq_ at the bottom of the class.

class MoldUDP64Publisher {
public:
    using SendBytes = std::function<void(std::string_view)>;
    // Called on each group commit (flush / end-of-session) with the new
    // high-water mark = the sequence number the NEXT packet will carry.
    // Persisting this durably (an fsync'd file the caller owns) lets a
    // restarted publisher resume the counter instead of resetting to 1 — see
    // setNextSequence() and P3-3.
    using SeqPersistFn = std::function<void(uint64_t)>;

    MoldUDP64Publisher(std::string session, SendBytes send,
                       size_t mtu = MOLD_DEFAULT_MTU)
        : session_(std::move(session)), send_(std::move(send)), mtu_(mtu),
          nextSeq_(1) {
        if (session_.size() > MOLD_SESSION_BYTES) {
            session_.resize(MOLD_SESSION_BYTES);
        }
    }

    // Override the starting sequence number. Subscribers reconnecting
    // after a gap-recovery cycle may need replay from a specific
    // sequence; production deployments persist the high-water mark.
    //
    // On a RESTART, load the persisted high-water and call this so the
    // feed resumes contiguously — a reconnecting subscriber that held
    // seq N-1 sees N next, not a false gap back to 1. We also anchor the
    // persistence floor here so a resumed counter never regresses on
    // disk.
    //
    // Deliberately NOT covered by assertPublishThread(): this is pre-publish
    // configuration, made by whichever thread reads the persisted high-water
    // at startup, which is not the thread that will go on to publish.
    // Latching the owner here would reject the very restart path the method
    // exists for. Call it before the first addMessage(), not during a run.
    void setNextSequence(uint64_t seq) {
        nextSeq_ = seq;
        if (seq > lastPersisted_) lastPersisted_ = seq;
    }
    uint64_t nextSequence() const { return nextSeq_; }

    // Install the durability hook for the sequence high-water mark. The
    // callback fires on every group commit with a strictly increasing
    // value, so a durable sink never records a regression.
    void setSequencePersistence(SeqPersistFn fn) { persistSeq_ = std::move(fn); }

    // Queue an application message into the current batch. Returns
    // the sequence number assigned to this message. If adding the
    // message would exceed the MTU, the current batch is flushed
    // first (and this message starts a new batch).
    uint64_t addMessage(const void* payload, uint16_t len) {
        assertPublishThread();
        size_t needed = sizeof(uint16_t) + len;
        if (batchedMessageBytes_ + needed > mtu_ - MOLD_HEADER_BYTES &&
            !pending_.empty()) {
            flush();
        }
        uint64_t seqAssigned = nextSeq_ + pending_.size();
        // Encode the length + payload directly into the pending buffer.
        size_t off = pendingBuf_.size();
        pendingBuf_.resize(off + needed);
        writeU16BE(pendingBuf_.data() + off, len);
        if (len > 0 && payload) {
            std::memcpy(pendingBuf_.data() + off + 2, payload, len);
        }
        pending_.push_back({static_cast<uint16_t>(off), len});
        batchedMessageBytes_ += needed;
        return seqAssigned;
    }

    // Flush the pending batch as a single MoldUDP64 packet.
    // Idempotent — flush() on an empty batch is a no-op (heartbeats
    // have a separate dedicated API).
    void flush() {
        // The empty-batch early return sits ABOVE the ownership check on
        // purpose: a flush with nothing pending emits no packet and moves no
        // sequence, so it is not a sequence-advancing call. That is what lets
        // ItchUdpPublisher::stop() (ItchUdpTransport.h:88) drain a quiesced
        // publisher from the shutdown thread without tripping the assert.
        if (pending_.empty()) return;
        assertPublishThread();
        emit(static_cast<uint16_t>(pending_.size()),
             pendingBuf_.data(), pendingBuf_.size());
        nextSeq_ += pending_.size();
        pending_.clear();
        pendingBuf_.clear();
        batchedMessageBytes_ = 0;
        ++packetsEmitted_;
        // Group commit: persist the new high-water AFTER the packet is on
        // the wire. Crashing between send and persist leaves the store one
        // batch behind, so a restart re-sends already-delivered seqs
        // (subscribers dedup) — never skips ahead into a false gap.
        persistHighWater();
    }

    // Send a heartbeat packet (MessageCount=0). Used by the venue to
    // assure subscribers the feed is alive during quiet markets. The
    // sequence number on a heartbeat is the next-to-be-published
    // (i.e., the SAME number that will appear on the next real
    // packet) — subscribers use this as a liveness check without
    // consuming a sequence slot.
    void sendHeartbeat() {
        // Reads nextSeq_ straight onto the wire, so it is a sequenced call
        // even though it does not advance the counter.
        assertPublishThread();
        // Flush any pending messages first so heartbeat doesn't
        // overtake real data.
        flush();
        emit(MOLD_HEARTBEAT, nullptr, 0);
        ++heartbeatsEmitted_;
    }

    // Send an end-of-session marker (MessageCount=0xFFFF). Terminal:
    // subscribers disconnect.
    void sendEndOfSession() {
        assertPublishThread();
        flush();
        emit(MOLD_END_OF_SESSION, nullptr, 0);
        ++endOfSessionsEmitted_;
        // Persist the terminal high-water so a next-session restart that
        // shares this counter resumes above it.
        persistHighWater();
    }

    // The explicit rebind assertPublishThread() calls for: the thread that has
    // been publishing gives the publisher up, and the next sequence-advancing
    // call claims it. For a setup thread that published (a start of day) before
    // handing the feed to the thread that publishes from then on. The caller
    // must stop publishing first, and the hand-off must happen-before the next
    // publish (a join, a lock, a queue).
    void releasePublishThread() {
#ifndef NDEBUG
        publishThread_ = std::thread::id{};
#endif
    }

    uint64_t packetsEmitted()       const { return packetsEmitted_; }
    uint64_t heartbeatsEmitted()    const { return heartbeatsEmitted_; }
    uint64_t endOfSessionsEmitted() const { return endOfSessionsEmitted_; }
    size_t   pendingCount()         const { return pending_.size(); }
    const std::string& session()    const { return session_; }

private:
    struct PendingMessage { uint16_t offset; uint16_t length; };

    // ─── Single-publisher-thread invariant, enforced ────────────────────
    // Every sequence-advancing call on one publisher instance must come from
    // the same thread. Debug builds check it; Release compiles it away to
    // nothing, member included, so the publish path is unchanged.
    //
    // The owner is latched on the FIRST sequence-advancing call rather than at
    // construction, because in the shipped wiring those are legitimately
    // different threads: ItchUdpPublisher::start() (ItchUdpTransport.h:71)
    // news this object on whichever thread brings the feed up — main, in
    // practice — while every addMessage()/flush() that follows arrives from
    // the book's worker thread (a symbol maps to exactly one worker,
    // MatchingEngine.cpp:264, and ItchPublisher is per book), or from the
    // ItchPublisher drain thread once enableAsyncPublishing() is on
    // (ItchPublisher.h:94). A construction-time latch would reject both.
    //
    // A deliberate hand-off — publish on thread A, join A, then publish on B —
    // also trips this, unless A calls releasePublishThread() first: the check
    // cannot tell a join from a race, so the hand-off has to be said.
    void assertPublishThread() {
#ifndef NDEBUG
        const std::thread::id self = std::this_thread::get_id();
        if (publishThread_ == std::thread::id{}) {
            publishThread_ = self;   // first advance claims the publisher
            return;
        }
        assert(publishThread_ == self &&
               "MoldUDP64Publisher: sequence advanced from a second thread. "
               "nextSeq_ is not atomic by design - one publisher instance, "
               "one publishing thread.");
#endif
    }

    // Persist the high-water mark durably, but only when it advances —
    // the value handed to the sink is strictly monotonic, so a durable
    // store never records a regression even across restarts.
    void persistHighWater() {
        if (persistSeq_ && nextSeq_ > lastPersisted_) {
            lastPersisted_ = nextSeq_;
            persistSeq_(nextSeq_);
        }
    }

    void emit(uint16_t messageCount, const uint8_t* body, size_t bodyLen) {
        if (!send_) return;
        std::vector<uint8_t> packet(MOLD_HEADER_BYTES + bodyLen);
        moldWriteHeader(packet.data(), session_, nextSeq_, messageCount);
        if (bodyLen > 0 && body) {
            std::memcpy(packet.data() + MOLD_HEADER_BYTES, body, bodyLen);
        }
        send_(std::string_view(reinterpret_cast<const char*>(packet.data()),
                               packet.size()));
    }

    std::string                  session_;
    SendBytes                    send_;
    SeqPersistFn                 persistSeq_;
    size_t                       mtu_;
    // The wire sequence number. A PLAIN uint64_t, deliberately not an atomic:
    // exactly one thread ever advances it (assertPublishThread() above says
    // which, and enforces it in debug builds), so an atomic would buy nothing
    // and cost a locked read-modify-write on the per-message publish path.
    //
    // What breaks if the rule is violated is the bad kind of breakage: nothing
    // is loud. Two threads interleaving `nextSeq_ += pending_.size()` lose
    // increments, so two different packets leave carrying the SAME sequence
    // number, or the counter skips a range no packet ever carried. The
    // publisher does not crash, nothing asserts at the venue, and the local
    // counters all look sane — the corruption exists only on the wire. Every
    // subscriber's gap detector (MoldUDP64Subscriber::feedPacket below) fires
    // at once, the entire subscriber base re-requests from
    // ItchRetransmissionService simultaneously, and MoldPacketJournal replays
    // the same broken numbers back at them, so recovery cannot repair it
    // either. A convention nobody wrote down is not enough to hold that up;
    // hence the debug check.
    uint64_t                     nextSeq_;
    uint64_t                     lastPersisted_{0};
    std::vector<PendingMessage>  pending_;
    std::vector<uint8_t>         pendingBuf_;
    size_t                       batchedMessageBytes_{0};
    uint64_t                     packetsEmitted_{0};
    uint64_t                     heartbeatsEmitted_{0};
    uint64_t                     endOfSessionsEmitted_{0};
#ifndef NDEBUG
    // Debug only, and guarded rather than merely unused so that a Release
    // object file is byte-identical to one built before this check existed.
    std::thread::id              publishThread_{};
#endif
};

// ─── Subscriber ─────────────────────────────────────────────────────────────
// Parses incoming MoldUDP64 packets, detects sequence gaps, and
// dispatches each application message via callback. A real
// subscriber would also drive the gap-recovery TCP request channel
// when a gap is detected; that's wired by the caller from the
// onGapDetected callback.
//
// DELIVERY IS IN ARRIVAL ORDER, NOT SEQUENCE ORDER (MD-2). onMessage fires
// for each message the first time it arrives. Messages that land ahead of a
// hole are delivered at once, before the missing ones; the missing ones are
// delivered later, when the retransmission brings them back through
// feedPacket. Duplicates are never delivered twice. So the `seq` passed to
// onMessage can go backwards after a gap. A consumer whose state depends on
// order — an ITCH order book, where an 'E' for an order whose 'A' sits in the
// hole cannot be applied — must buffer by `seq` and apply messages only up
// to nextExpectedSequence(), the contiguous front. This class does not hold
// messages back, so a consumer that only counts or logs pays nothing.

class MoldUDP64Subscriber {
public:
    using OnMessage     = std::function<void(uint64_t seq, const uint8_t* data, size_t len)>;
    using OnGapDetected = std::function<void(uint64_t expectedSeq, uint64_t receivedSeq)>;
    using OnEndOfSession = std::function<void()>;

    MoldUDP64Subscriber() = default;

    void setExpectedSession(std::string session) {
        expectedSession_ = std::move(session);
    }
    void setOnMessage(OnMessage cb)         { onMessage_ = std::move(cb); }
    void setOnGapDetected(OnGapDetected cb) { onGap_ = std::move(cb); }
    void setOnEndOfSession(OnEndOfSession cb) { onEos_ = std::move(cb); }

    // Feed one whole UDP datagram. Returns false on structural error
    // (header missing / message length overruns); the caller can
    // count these for diagnostics. Sequence gaps DON'T return false —
    // they fire onGapDetected and the subscriber resumes from the
    // newly-received sequence (the recovery channel is the caller's
    // responsibility).
    bool feedPacket(const uint8_t* data, size_t len) {
        MoldHeader hdr;
        if (!moldReadHeader(data, len, hdr)) {
            framingErrors_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (!expectedSession_.empty() && hdr.session != expectedSession_) {
            // Different session ID — venue restart or wrong feed.
            sessionMismatches_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        if (hdr.messageCount == MOLD_END_OF_SESSION) {
            if (onEos_) onEos_();
            return true;
        }
        if (hdr.messageCount == MOLD_HEARTBEAT) {
            // Heartbeat carries no messages and does NOT consume a
            // sequence number. Its seq is the publisher's next one, so a
            // value past what we hold reveals a silent gap. Report it like
            // any other, but never move the front: a gap is closed only by
            // the missing messages arriving (MD-1 — moving it here made the
            // retransmission look like duplicates and dropped it).
            reportGapBelow(hdr.sequenceNumber);
            heartbeatsReceived_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        // Real-data packet. The header's sequence is the seq of the
        // FIRST message in this packet.
        uint64_t firstSeq = hdr.sequenceNumber;
        reportGapBelow(firstSeq);
        // NOTE: nextExpectedSeq_ is deliberately NOT bumped to firstSeq
        // here. Messages ahead of the hole are still delivered, but the
        // contiguous "next expected" front only advances once the
        // missing range is actually recovered (see deliverSequenced).

        const uint8_t* p = data + MOLD_HEADER_BYTES;
        const uint8_t* end = data + len;
        for (uint16_t i = 0; i < hdr.messageCount; ++i) {
            if (end - p < 2) { ++framingErrors_; return false; }
            uint16_t mlen = readU16BE(p);
            p += 2;
            if (static_cast<size_t>(end - p) < mlen) {
                ++framingErrors_;
                return false;
            }
            deliverSequenced(firstSeq + i, p, mlen);
            p += mlen;
        }
        return true;
    }

    uint64_t nextExpectedSequence() const { return nextExpectedSeq_.load(std::memory_order_relaxed); }
    uint64_t messagesDelivered()    const { return messagesDelivered_.load(std::memory_order_relaxed); }
    uint64_t gapsObserved()         const { return gapsObserved_.load(std::memory_order_relaxed); }
    uint64_t heartbeatsReceived()   const { return heartbeatsReceived_.load(std::memory_order_relaxed); }
    uint64_t framingErrors()        const { return framingErrors_.load(std::memory_order_relaxed); }
    uint64_t sessionMismatches()    const { return sessionMismatches_.load(std::memory_order_relaxed); }

private:
    // A packet or heartbeat starting at `seq` arrived. Every sequence below
    // accountedTo_ has been received or reported missing, so a hole between
    // there and `seq` is new: report it EXACTLY ONCE. Later live packets — and
    // the gap packet itself if re-seen — don't re-fire it, and a second loss
    // while the first is still open is reported as its own range (MD-3: one
    // watermark used to hide it). Holes close when recovered / retransmitted
    // messages flow back through feedPacket and advance nextExpectedSeq_.
    void reportGapBelow(uint64_t seq) {
        const uint64_t from = std::max(accountedTo_,
                                       nextExpectedSeq_.load(std::memory_order_relaxed));
        if (seq > from) {
            if (onGap_) onGap_(from, seq);
            gapsObserved_.fetch_add(1, std::memory_order_relaxed);
        }
        accountedTo_ = std::max(accountedTo_, seq);
    }

    // Deliver one sequenced message, maintaining the contiguous
    // "next expected" front. Both live and recovered / retransmitted
    // messages flow through here: a message that fills the current hole
    // advances nextExpectedSeq_ (merging any higher sequences buffered
    // early while the gap was outstanding), so once a gap is recovered
    // it is never re-detected. Messages already delivered (below the
    // front, or already buffered ahead) are dropped as duplicates.
    void deliverSequenced(uint64_t seq, const uint8_t* msg, size_t mlen) {
        uint64_t front = nextExpectedSeq_.load(std::memory_order_relaxed);
        if (seq < front || receivedAhead_.count(seq)) return;  // duplicate
        accountedTo_ = std::max(accountedTo_, seq + 1);
        if (onMessage_) onMessage_(seq, msg, mlen);
        messagesDelivered_.fetch_add(1, std::memory_order_relaxed);
        if (seq == front) {
            uint64_t next = seq + 1;
            // Merge the contiguous run buffered ahead of the hole.
            while (!receivedAhead_.empty() &&
                   *receivedAhead_.begin() == next) {
                receivedAhead_.erase(receivedAhead_.begin());
                ++next;
            }
            nextExpectedSeq_.store(next, std::memory_order_relaxed);
        } else {
            receivedAhead_.insert(seq);  // ahead of the hole — buffer
        }
    }

    std::string     expectedSession_;
    OnMessage       onMessage_;
    OnGapDetected   onGap_;
    OnEndOfSession  onEos_;
    std::atomic<uint64_t> nextExpectedSeq_{1};
    std::set<uint64_t>    receivedAhead_;     // delivered seqs above the front
    uint64_t              accountedTo_{0};    // all below: received or reported
    std::atomic<uint64_t> messagesDelivered_{0};
    std::atomic<uint64_t> gapsObserved_{0};
    std::atomic<uint64_t> heartbeatsReceived_{0};
    std::atomic<uint64_t> framingErrors_{0};
    std::atomic<uint64_t> sessionMismatches_{0};
};

}  // namespace OrderMatcher
