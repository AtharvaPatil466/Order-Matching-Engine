#pragma once
// Standby — a node that follows a primary's journal and can take over from it
// (docs/HighAvailability.md 5.3 and 11, phase 1; the link is ReplicationLink.h).
//
// Following. Every record goes to this node's own journal first, synced, with
// the index and term the primary gave it; then to the books, through the call a
// restart replays with (MatchingEngine::applyRecord); then the reports it causes
// go to this node's report store, numbered as the primary numbers them, and the
// store is marked. A crash between any two of these is an ordinary restart:
// replay makes up the rest. The engine never starts: no order is admitted, no
// timer, sweep or scheduler runs, and nothing is journaled that the primary did
// not journal. The one write of its own is a checkpoint, taken between two
// batches at the engine's usual thresholds, which bounds the file and moves no
// index (a checkpoint's records have none).
//
// A record the books refuse, or a report that is not the stored one, means the
// two nodes differ. The standby then takes nothing more, says so, stays up to
// be looked at, and refuses to be promoted. A journal or report store that
// cannot be written ends the same way.
//
// Promotion (promote()): the link is stopped; term + 1 is made durable; the
// standby mark goes; replay ends; the owner opens the feeds, workers, timers,
// scheduler and order port. Each step is done once, so a call after a failure
// goes on where the last one stopped, with the same term.
//
// The standby mark, <journal>.standby, exists from the first boot as a standby
// until the new term is durable. Without --standby-of a marked journal is
// refused (JournalBoot.h): that node would write under the old primary's term.
// So a crash during a promotion leaves a node that starts only as a standby,
// or, once the mark is gone, as a primary of the new term. With --standby-of it
// is always a standby, a promoted one too: whoever promotes a node takes the
// flag away before it is started again.

#include "ReplicationLink.h"
#include "ReportRebuild.h"
#include "TermStore.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>

namespace OrderMatcher {

class Standby : public ReplicationSink {
public:
    struct Owner {
        // The receiver's: stop() (no append once it returns; may be called
        // again) and status().
        std::function<void()> stopLink;
        std::function<ReplicationStatus()> linkStatus;
        // Everything a primary runs and a standby does not. False, `err` saying
        // why, when a part did not open; it is then called again.
        std::function<bool(std::string& err)> open;
    };

    // After bootJournal(..., follow = true). `reports` follows the journal into
    // the report store and is the engine's replay listener; null without a store.
    Standby(MatchingEngine& engine, ReportRebuild* reports);
    ~Standby() override;

    // False when this node cannot follow: its term file does not load, or its
    // report store is not the primary's (ReportRebuild::mismatch).
    bool start(Owner owner, std::string& err);

    // ReplicationSink, on the receiver's thread.
    LogPosition last() override;
    bool append(std::span<const JournalEntry> entries, std::string& err) override;
    uint64_t term() override { return term_.load(std::memory_order_acquire); }
    uint32_t lastDigest() override;

    // Makes this node the primary of a new term. True once its order port is
    // open (again true, with the same term, if it already was). False with why
    // not: safe to call again. The caller has made sure the old primary is dead.
    bool promote(uint64_t& newTerm, std::string& err);

    // The link's status, with this node's role and term; lastRefusal says why it
    // stopped applying, if it did. Any thread.
    ReplicationStatus status() const;

    bool promoted() const { return promoted_.load(std::memory_order_acquire); }
    // Why this standby takes nothing more; empty while it is well. Any thread.
    std::string fault() const;

    // The owner's thread, now and then: a standby that has stopped applying
    // lets go of the link, so the primary holds nothing for it.
    void stopLinkIfFaulted();
    // The process is stopping: waits out a promotion, then refuses any other,
    // and stops the link.
    void close();

    static std::string markPath(const std::string& journal) { return journal + ".standby"; }

private:
    enum class Step { Follow, LinkStopped, TermDurable, MarkGone, ReplayDone, Open };

    bool stop(const std::string& why, std::string& err);   // sets fault_; false
    bool advance(std::string& err);
    void reached(Step step, const char* name);

    MatchingEngine& engine_;
    ReportRebuild* reports_;
    Owner owner_;
    TermStore terms_;                    // promote() alone, after start()
    std::atomic<uint64_t> term_{0};
    std::atomic<uint64_t> applied_{0};   // the last record in the books
    std::atomic<bool> leaving_{false};   // promoting or closing: append refuses
    std::atomic<bool> promoted_{false};
    std::mutex promoteMutex_;            // guards the three below
    Step step_{Step::Follow};
    uint64_t newTerm_{0};
    bool closed_{false};
    mutable std::mutex faultMutex_;
    std::string fault_;
};

}  // namespace OrderMatcher
