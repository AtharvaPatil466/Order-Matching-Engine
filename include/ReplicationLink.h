#pragma once
// ReplicationLink — a primary ships its durable journal records to one warm
// standby (docs/HighAvailability.md, phase 1; include/ReplicationWire.h has the
// bytes on the wire). Asynchronous: an ack to a client waits for nothing here,
// so a record acked and not yet shipped is lost if the primary is.
//
// The primary LISTENS (ReplicationShipper) and the standby CONNECTS
// (ReplicationReceiver) and reconnects with backoff. Each has one thread of its
// own. The shipper reads the journal FILE, never past Journal::durableIndex(),
// and takes no lock of the engine's: a standby that stops reading costs the
// primary one frame and a socket buffer.
//
// Both ends refuse the connection, and log both values, when the cluster id,
// configuration hash, journal format or term differ, when both are the same
// node, or when the standby's last record is not the primary's record at that
// index. Nothing is cut or guessed: the operator copies the primary's journal
// and term file (docs/Runbook.md).

#include "Journal.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace OrderMatcher {

struct ReplicationIdentity {
    std::string clusterId;   // at most 64 bytes, like nodeId
    std::string nodeId;
    uint64_t    configHash{0};
    uint32_t    journalFormat{JOURNAL_FORMAT_CURRENT};   // Journal::formatVersion()
};

// Where the standby hands records. Called on the receiver's thread, in index
// order, without a gap; term() also from there, before every append.
struct ReplicationSink {
    virtual ~ReplicationSink() = default;
    // The last record durable here (Journal::lastPosition() between appends).
    virtual LogPosition last() = 0;
    // Write, sync, then apply. True once all of them are durable and applied.
    // False, `err` saying why, drops the connection; it is retried from last().
    virtual bool append(std::span<const JournalEntry> entries, std::string& err) = 0;
    // This node's durable term. A stream of any other is refused.
    virtual uint64_t term() = 0;
    // Journal::lastDigest(): the content of the record at last(), so that two
    // journals written apart in one term are told apart. 0: not known, not checked.
    virtual uint32_t lastDigest() { return 0; }

    // With a quorum only (ReplicationQuorum.h). There append() writes and syncs
    // and applies nothing: a record may still be cut until it is committed.
    // Never two calls at once, on whichever thread.
    //
    // Drop every record after `index`, durably (Journal::truncateTo). Never one
    // that commit() has covered.
    virtual bool truncateTo(uint64_t, std::string& err) { return notHere(err); }
    // Every record through `index`, which is durable here, is committed: apply.
    // It only rises. False, `err` saying why, when this node cannot go on.
    virtual bool commit(uint64_t, std::string& err) { return notHere(err); }
    // This node was elected: put the term on the journal (Journal::setTerm) and
    // make a TermStart record durable. No call follows a true return.
    virtual bool beginTerm(uint64_t, std::string& err) { return notHere(err); }
    // Asked several times a second while this node does not lead, records or
    // none: can it still take one? False, `err` saying why, when its journal's
    // file was removed or replaced.
    virtual bool check(std::string&) { return true; }

private:
    static bool notHere(std::string& err) {
        err = "this node keeps no journal for a quorum";
        return false;
    }
};

struct ReplicationStatus {
    enum class Role : uint8_t { Primary, Standby };
    Role        role{Role::Primary};
    std::string peer;               // the other end's node id; the last one when not connected
    bool        connected{false};   // and past the handshake
    uint64_t    term{0};
    // Primary: sent to the standby. Standby: what the primary has durable, as
    // last heard.
    uint64_t    shippedIndex{0};
    uint64_t    ackedIndex{0};      // durable on the standby
    // What a failover now would lose: durable on the primary, not acked. While
    // disconnected the primary's goes on counting and the standby's stands still.
    uint64_t    lagRecords{0};
    uint64_t    lagBytes{0};
    double      secondsSinceAck{-1.0};   // -1: none yet
    std::string lastRefusal;        // why the last connection was refused; "" once one succeeds
    // A peer holds a higher term than this node: another primary was promoted,
    // and this one must be stopped. Never cleared.
    bool        higherTermSeen{false};

    // With a quorum only.
    struct Peer {
        std::string nodeId;
        bool        connected{false};   // a replica of this primary, or the primary followed
        uint64_t    ackedIndex{0};      // on a primary: durable there, in this term
    };
    std::vector<Peer> peers;
    uint64_t    durableIndex{0};
    uint64_t    committedIndex{0};
    bool        journalOnly{false};
    bool        blank{false};       // its disk was empty: no vote until it has the primary's records
};

struct ReplicationShipperOptions {
    std::string bindAddress{"127.0.0.1"};
    uint16_t    port{0};            // 0: any; boundPort() says which
    // A checkpoint drops records the standby may still need, so while one is
    // connected, or was less than `checkpointWait` ago, a checkpoint waits up to
    // that long for it to catch up, and is skipped (to be tried again) if it is
    // still behind then. Once the journal is this large the checkpoint goes
    // ahead, and the standby needs a copy.
    uint64_t    checkpointHoldBytes{256ull << 20};
    std::chrono::milliseconds checkpointWait{5000};
    // Make every record appended so far durable: MatchingEngine::syncDurableIndex.
    // Called before a checkpoint waits; without it, a wait for records still in
    // a commit batch lasts until something else commits them.
    std::function<void()> syncJournal;
    // A peer that says nothing for this long is dropped.
    std::chrono::milliseconds peerTimeout{10000};
};

// The primary's side. `journal` must outlive it, and its term must be set
// before start(). Stop it AFTER the engine's final checkpoint: stopped earlier,
// that checkpoint cannot wait for the standby, which then needs a copy.
class ReplicationShipper {
public:
    ReplicationShipper(Journal& journal, ReplicationIdentity self,
                       ReplicationShipperOptions options = {});
    ~ReplicationShipper();
    ReplicationShipper(const ReplicationShipper&) = delete;
    ReplicationShipper& operator=(const ReplicationShipper&) = delete;

    bool start(std::string& err);
    void stop();
    uint16_t boundPort() const;
    // For the next handshake; a standby already attached is not asked again.
    void setConfigHash(uint64_t hash);
    ReplicationStatus status() const;   // any thread

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct ReplicationReceiverOptions {
    std::string host{"127.0.0.1"};   // an IPv4 address or a name
    uint16_t    port{0};
    std::chrono::milliseconds minBackoff{50};
    std::chrono::milliseconds maxBackoff{2000};
    std::chrono::milliseconds peerTimeout{10000};
};

// The standby's side. `sink` must outlive it.
class ReplicationReceiver {
public:
    ReplicationReceiver(ReplicationSink& sink, ReplicationIdentity self,
                        ReplicationReceiverOptions options);
    ~ReplicationReceiver();
    ReplicationReceiver(const ReplicationReceiver&) = delete;
    ReplicationReceiver& operator=(const ReplicationReceiver&) = delete;

    bool start(std::string& err);
    // Returns once no append can follow. Not from inside a sink call.
    void stop();
    ReplicationStatus status() const;   // any thread

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace OrderMatcher
