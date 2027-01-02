#pragma once
// ReplicationQuorum — what the rest of the engine sees of quorum replication
// (docs/HighAvailability.md §5, phase 2): the peers, the point up to which the
// log is committed, and the vote.

#include "Journal.h"
#include "ReplicationLink.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace OrderMatcher {

struct QuorumPeer { std::string nodeId, host; uint16_t port; };

class CommitPoint {            // written by the replication threads, read by any thread
public:
    // Highest committed log index. Never goes down.
    uint64_t committed() const { return committed_.load(std::memory_order_acquire); }
    // A higher term was heard. Never goes back to false, and committed() does
    // not move after it.
    bool deposed() const { return deposed_.load(std::memory_order_acquire); }

    // Wakes the event thread, after either of the two changed; never called
    // under a lock. What it uses must outlive the replication threads. One set
    // late has missed the changes before it: read both once after setting it.
    void onAdvance(std::function<void()> wake) {
        std::lock_guard<std::mutex> lock(mutex_);
        wake_ = std::move(wake);
    }

    // The replication threads' side (and a test's). Both ignore what would go back.
    void advanceTo(uint64_t index) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (deposed_ || index <= committed_) return;
            committed_.store(index, std::memory_order_release);
        }
        wake();
    }
    void depose() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (deposed_) return;
            deposed_.store(true, std::memory_order_release);
        }
        wake();
    }

private:
    void wake() {
        std::function<void()> wake;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            wake = wake_;
        }
        if (wake) wake();
    }

    std::mutex            mutex_;   // orders the writers; guards wake_
    std::function<void()> wake_;
    std::atomic<uint64_t> committed_{0};
    std::atomic<bool>     deposed_{false};
};

struct QuorumOptions {
    std::string bindAddress{"127.0.0.1"};
    uint16_t    port{0};             // 0: any; boundPort() says which
    std::vector<QuorumPeer> peers;   // the OTHER voting nodes
    bool        journalOnly{false};  // a witness: it votes and keeps the journal
    // A checkpoint never drops a record that is not committed: it waits up to
    // `checkpointWait` for that and for the connected replicas, and is skipped
    // otherwise. Once the journal is this large only the commit is waited for.
    uint64_t    checkpointHoldBytes{256ull << 20};
    std::chrono::milliseconds checkpointWait{5000};
    std::function<void()> syncJournal;   // as ReplicationShipperOptions'
    std::chrono::milliseconds peerTimeout{10000};
    std::chrono::milliseconds minBackoff{50};
    // Short: after a vote the new primary has no quorum until a replica finds it.
    std::chrono::milliseconds maxBackoff{500};
    // The node's report store: sent with the journal to a replica that needs both
    // (QuorumCopy.h), and replaced by the primary's when this one does. "" on a
    // witness.
    std::string reportStore;
    // This node's files were replaced by the primary's, and nothing in memory is
    // of them: end the process, at once, to be started again. Called on a thread
    // of the node. Without it the node takes no copy, and says that it needs one.
    std::function<void()> restart;
    // After a copy a checkpoint is put off this long for the replica to come back.
    std::chrono::milliseconds copyGrace{30000};
    // How long requestPromotion asks before it gives up. No safety rests on it.
    std::chrono::milliseconds voteTimeout{5000};
};

// One voting node: QuorumCore behind a lock, with its sockets and threads. It
// starts as a replica whatever it was before, follows whichever peer is
// primary, answers votes, and ships to the others once it is elected.
//
// All sink calls are made under one lock, never two at once. `journal`, `sink`
// and `commit` must outlive it. It alone writes <journal>.term while it runs.
// Stop it AFTER the engine's final checkpoint.
class QuorumNode {
public:
    QuorumNode(Journal& journal, ReplicationSink& sink, CommitPoint& commit, ReplicationIdentity self,
               QuorumOptions options);
    ~QuorumNode();
    QuorumNode(const QuorumNode&) = delete;
    QuorumNode& operator=(const QuorumNode&) = delete;

    bool start(std::string& err);
    void stop();   // not from inside a sink call
    uint16_t boundPort() const;
    void setConfigHash(uint64_t hash);   // for the next handshake
    ReplicationStatus status() const;    // any thread

    // Runs the vote. True once this node is primary of newTerm: a quorum has
    // durably voted for it, and the record that starts the term is durable HERE.
    // That record, and all before it, are committed once CommitPoint says so.
    // Blocks for up to voteTimeout. Asked of the primary, it is true at once.
    //
    // Of a witness: it leads only to pass on records that no living engine has.
    // It adds none but the one that starts its term, and opens nothing. Once an
    // engine has them all, ask that engine: the witness votes for it and is a
    // replica again, without a restart and without CommitPoint::deposed().
    // Asked too early the engine is refused, and the witness gives way all the
    // same, to its higher term: ask the witness again.
    bool requestPromotion(uint64_t& newTerm, std::string& err);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A witness's sink: the journal and nothing else.
class JournalOnlySink : public ReplicationSink {
public:
    explicit JournalOnlySink(Journal& journal) : journal_(journal) {}
    LogPosition last() override { return journal_.lastPosition(); }
    uint64_t term() override { return journal_.term(); }
    bool append(std::span<const JournalEntry> entries, std::string& err) override {
        return journal_.appendReplicated(entries, err);
    }
    bool truncateTo(uint64_t index, std::string& err) override { return journal_.truncateTo(index, err); }
    bool commit(uint64_t, std::string&) override { return true; }
    bool beginTerm(uint64_t term, std::string& err) override {
        if (!journal_.setTerm(term)) return (err = "the journal holds a higher term"), false;
        journal_.logTermStart();
        journal_.flush();
        return true;
    }
    bool check(std::string& err) override {
        (void)journal_.haltIfIdleFileGone();
        if (!journal_.halted()) return true;
        err = "the journal has halted: a write failed, or its file was removed or replaced";
        return false;
    }

private:
    Journal& journal_;
};

// requestPromotion of the QuorumNode started in this process; false without one.
bool requestPromotion(uint64_t& newTerm, std::string& err);

}  // namespace OrderMatcher
