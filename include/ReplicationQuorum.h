#pragma once
// ReplicationQuorum — what the rest of the engine sees of quorum replication
// (docs/HighAvailability.md §5, phase 2): the peers, the point up to which the
// log is committed, and the vote.

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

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

// Runs the vote. True once this node is primary of newTerm and that is durable on a quorum.
bool requestPromotion(uint64_t& newTerm, std::string& err);

}  // namespace OrderMatcher
