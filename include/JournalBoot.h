#pragma once
// JournalBoot — the one boot-time journal sequence every binary runs.
//
// Enabling, refusing and replaying a journal is safety-critical, and this
// codebase's most repeated defect is drift between hand-copied variants of the
// same logic. So the engine binary and the order-entry binary share this
// function instead of each carrying its own copy of it.

#include "CliFlags.h"
#include "DurableFile.h"
#include "Journal.h"
#include "MatchingEngine.h"
#include "TermStore.h"

#include <cstddef>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>

#include <unistd.h>

namespace OrderMatcher {

// Enables the journal named by --journal / OB_JOURNAL_PATH, refuses what must be
// refused, and replays the rest into `engine`. Returns 0 to carry on booting, or
// the exit code the process should return. With no journal configured it does
// nothing and returns 0.
//
// Must run before any worker starts and before any listener accepts. Replay
// drives the books directly rather than through the submit path, so a worker or
// an admitted order running alongside it would race it — and being ahead of both
// is also why replay cannot re-journal what it applies: it never reaches the
// code that writes entries.
//
// The node's term (TermStore.h) lives beside the journal, in <journal>.term.
// `policy` is when appends reach the disk (see MatchingEngine::enableJournal):
// the order-entry binary passes Immediate so that its acks are durable.
//
// `follow`: this node is a standby (Standby.h). The books stay in replay mode
// for the records still to come, and the journal gets the standby mark, which
// refuses every boot without `follow` until a promotion takes it away.
inline int bootJournal(MatchingEngine& engine, int argc, char** argv,
                       Journal::SyncPolicy policy = Journal::SyncPolicy::GroupCommit,
                       bool follow = false) {
    const std::string journalPath = flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH");
    if (journalPath.empty()) return 0;

    // Before the journal is opened: nothing of this node's may be appended to a
    // log it was following, under a term that is still the old primary's.
    const std::string standbyMark = journalPath + ".standby";
    if (!follow && ::access(standbyMark.c_str(), F_OK) == 0) {
        std::cerr << "[Engine] FATAL: " << journalPath << " is a standby's (" << standbyMark
                  << " exists).\n"
                  << "        Started as a primary it would write under the old primary's term, and\n"
                  << "        two nodes could then take orders in one term. Refusing to start. A\n"
                  << "        node of a quorum always starts with --peers. For a pair, start\n"
                  << "        it with --standby-of and promote it (POST /promote), which writes a new\n"
                  << "        term first and removes the mark.\n";
        return 1;
    }

    // A journal we cannot safely append to is not the same as no journal.
    // Starting anyway would serve an empty or partial book while the real
    // resting orders sit on disk, or append where replay can never reach — and
    // the operator would have no reason to suspect it, because a book missing
    // orders looks like any other book. The Journal prints what is wrong and
    // how to repair it; refusing to boot is what makes someone read it.
    if (!engine.enableJournal(journalPath, policy)) {
        std::cerr << "[Engine] FATAL: journal at " << journalPath
                  << " could not be opened safely (see the [Journal] message above).\n"
                  << "        Refusing to start. Follow the repair it gives, move the\n"
                  << "        file aside to start fresh, or replay it with the build\n"
                  << "        that wrote it.\n";
        return 1;
    }
    std::cout << "[Engine] Journal enabled at " << journalPath << "\n";
    if (follow) {
        if (engine.getJournal()->formatVersion() < JOURNAL_FORMAT_CURRENT) {
            std::cerr << "[Engine] FATAL: " << journalPath << " is in format v3, which has no terms:\n"
                      << "        a standby cannot follow with it. Copy the primary's journal once the\n"
                      << "        primary has rewritten its own (any clean stop does).\n";
            return 1;
        }
        if (const char* what = replaceFileDurably(standbyMark, "ob-standby v1\n")) {
            std::cerr << "[Engine] FATAL: standby mark " << standbyMark << ": " << what << ": "
                      << std::strerror(errno) << ". Refusing to start.\n";
            return 1;
        }
    }

    // Records are written under this node's term. No file is a first boot, at
    // term 1. The term is never taken from the journal: one that holds a higher
    // term than the file means the file was lost or is another node's, and
    // writing under it could let two primaries share a term.
    if (Journal* j = engine.getJournal()) {
        TermStore term(journalPath + ".term");
        std::string error;
        const uint64_t held = j->lastPosition().term;
        if (!term.load(error) ||
            (term.term() == 0 && held <= 1 && !term.advanceTo(1, error))) {
            std::cerr << "[Engine] FATAL: " << error << "\n"
                      << "        It holds the term this node writes its journal under, and a\n"
                      << "        guess could be too low. Refusing to start. The journal's last\n"
                      << "        record is of term " << held << ". Restore the file from a copy; on a node\n"
                      << "        that has only ever run alone (term 1), removing it is safe.\n";
            return 1;
        }
        if (!j->setTerm(term.term())) {
            std::cerr << "[Engine] FATAL: " << journalPath << " holds records of term " << held
                      << ", but this node's\n"
                      << "        term file " << term.path()
                      << (term.term() == 0 ? " does not exist"
                                           : " says term " + std::to_string(term.term()))
                      << ".\n"
                      << "        The file was lost or belongs to another journal. Refusing to\n"
                      << "        start: restore the term file that was beside this journal.\n";
            return 1;
        }
    }
    // This process is the journal's writer, so cut a torn final write now: the
    // first append would anyway, but here the log says so before anything is
    // accepted. Not in enableJournal, which read-only tools also call.
    if (Journal* j = engine.getJournal()) j->cutTornTail();
    if (Journal* j = engine.getJournal(); j && j->halted()) {
        std::cerr << "[Engine] FATAL: could not cut the torn tail of " << journalPath
                  << " (see the [Journal] message above).\n"
                  << "        Refusing to start on a journal that writes nothing.\n";
        return 1;
    }

    // RECOVER. The engine binary used to write a write-ahead log and never read
    // it back: replayJournal() existed, was covered by tests, and was called by
    // tools/JournalReplayCLI and nothing else. Every restart opened an EMPTY BOOK
    // while the resting orders sat on disk — and, as the refusal above says
    // about an unreadable journal, nothing about the running system told anyone.
    const size_t recoverable = engine.getJournal()
                             ? engine.getJournal()->strictPrefixEntries() : 0;

    // REFUSE A JOURNAL THAT MAY HOLD ORDERS NOBODY SENT.
    //
    // Until cdd45ac the engine binary seeded 200 synthetic Limit orders per
    // symbol at boot, as participants 1 and 2 — and enableJournal ran BEFORE that
    // loop, so every journal such a build wrote holds them. Replaying one
    // restores those orders and reports "Replayed 400 of 400" while doing it.
    // Reproduced on a journal written by the 1bfa4fc binary: 10 bid and 10 ask
    // levels on both symbols, liquidity no client submitted, ready to be traded
    // against.
    //
    // This is a content judgement, not a read error — the records frame
    // perfectly — so it is checked here rather than by setting recoveryFailed_,
    // which would also block appending and offer no way out.
    //
    // The override exists because an operator upgrading a node with a live
    // journal has a real decision, and it has to be theirs: once replayed, the
    // synthetic orders are indistinguishable from real ones, so nothing here can
    // clean them up afterwards.
    const bool replayLegacy = flagOrEnvBool(argc, argv, "--replay-legacy-journal",
                                            "OB_REPLAY_LEGACY_JOURNAL");
    const uint64_t epoch = engine.getJournal() ? engine.getJournal()->contentEpoch()
                                               : JOURNAL_EPOCH_NO_SEEDING;
    if (recoverable > 0 && epoch == JOURNAL_EPOCH_LEGACY && !replayLegacy) {
        std::cerr << "[Engine] FATAL: " << journalPath << " may hold orders nobody sent\n"
                  << "        (journal content epoch " << epoch << "; this build writes "
                  << JOURNAL_EPOCH_NO_SEEDING << "). Its\n"
                  << "        lineage began with a build that seeded synthetic orders at startup:\n"
                  << "        either that build wrote it, or it is a checkpoint of one replayed\n"
                  << "        under --replay-legacy-journal (checkpoints inherit the epoch).\n"
                  << "        It holds " << recoverable << " recoverable entries, and replaying them\n"
                  << "        could rest up to 200 orders per symbol for participants 1 and 2\n"
                  << "        that no client sent. Clients would trade against them.\n"
                  << "        Inspect it:  JournalReplayCLI --journal " << journalPath
                  << " --stats\n"
                  << "        Start clean: move the file aside.\n"
                  << "        Replay anyway, having decided the contents are real:\n"
                  << "        --replay-legacy-journal (OB_REPLAY_LEGACY_JOURNAL=1).\n";
        return 1;
    }
    if (replayLegacy && epoch == JOURNAL_EPOCH_LEGACY) {
        std::cout << "[Engine] WARNING: replaying a legacy journal on request — it may\n"
                     "         hold synthetic startup orders for participants 1 and 2.\n"
                     "         It stays marked legacy through every checkpoint, so this\n"
                     "         flag will be needed on each boot of it: nothing can certify\n"
                     "         the book clean once synthetic and real orders are mixed.\n";
    }

    if (recoverable > 0 && engine.getJournal()->formatVersion() < JOURNAL_FORMAT_CURRENT) {
        std::cout << "[Engine] NOTE: this journal is in format v3. It stays so until the next\n"
                     "         checkpoint, which every clean stop makes; that rewrites it as\n"
                     "         v" << JOURNAL_FORMAT_CURRENT
                  << ", and a build that writes v3 cannot read it again. To keep the\n"
                     "         way back, copy the file now (docs/Runbook.md, upgrades).\n";
    }

    const size_t replayed = engine.replayJournal(/*finish=*/!follow);

    // A checkpoint order replay could not put back has no other record: the
    // checkpoint replaced the journal that held its history. Serving the book
    // without it, the next checkpoint would erase it for good.
    if (const size_t refused = engine.restoreRefusals(); refused > 0) {
        std::cerr << "[Engine] FATAL: " << refused << " resting order(s) in the checkpoint in "
                  << journalPath << " could not be\n"
                  << "        restored (checkpoint_restore_refused in the log names each one\n"
                  << "        and why: a price outside the instrument band, a pool smaller\n"
                  << "        than the one that wrote it). Refusing to start without them.\n"
                  << "        Start with the configuration that wrote the checkpoint.\n";
        return 1;
    }

    // The same for any other entry the live engine applied and replay refused:
    // the book it recovered is not the one that was journaled. A legacy
    // journal replayed on request is the exception, logged loudly: the flag
    // already says nothing can certify that book, and older builds journaled
    // what newer guards refuse.
    if (const size_t refused = engine.replayRefusals(); refused > 0) {
        if (replayLegacy && epoch == JOURNAL_EPOCH_LEGACY) {
            std::cout << "[Engine] WARNING: " << refused << " journal entr"
                      << (refused == 1 ? "y" : "ies") << " applied when written could not be\n"
                      << "         replayed (replay_entry_refused in the log names each one).\n"
                      << "         Starting anyway, under --replay-legacy-journal.\n";
        } else {
            std::cerr << "[Engine] FATAL: " << refused << " journal entr"
                      << (refused == 1 ? "y" : "ies") << " in " << journalPath
                      << " that the engine applied\n"
                      << "        when it wrote them could not be replayed\n"
                      << "        (replay_entry_refused in the log names each by sequence\n"
                      << "        number and why: a price outside a band narrowed since, a\n"
                      << "        pool smaller than the one that wrote it). The recovered book\n"
                      << "        would not be the journaled one. Refusing to start.\n"
                      << "        Start with the configuration that wrote the journal.\n";
            return 1;
        }
    }

    if (follow && engine.commitPoint()) {
        std::cout << "[Engine] Replica of a quorum: the journal's checkpoint is applied; its last\n"
                     "         record is " << engine.getJournal()->lastIndex()
                  << ", and what is committed of the rest follows.\n";
        return 0;
    }
    if (recoverable > 0 && replayed == 0) {
        std::cerr << "[Engine] FATAL: journal holds " << recoverable
                  << " recoverable entries but replay applied none.\n"
                  << "        Refusing to start with an empty book on top of a\n"
                  << "        journal that has state in it. Inspect it with\n"
                  << "        JournalReplayCLI --journal " << journalPath
                  << " --stats\n";
        return 1;
    }
    std::cout << "[Engine] Replayed " << replayed << " of " << recoverable
              << " recoverable journal entries\n";
    if (replayed != recoverable) {
        std::cout << "[Engine] NOTE: counts differ — entries at or below an\n"
                     "         already-seen sequence number are skipped.\n";
    }

    // replayJournal counts entries APPLIED: one refused (above) is not
    // counted, and a cancel that found no order is, because the live worker
    // journals those too. `replayed == recoverable` still does not prove the
    // book matches the journaled one in every field: replay re-runs the
    // matching, so it shows the entries applied, not that they matched as
    // they did live. CheckpointEquivalenceTest is what checks that.
    return 0;
}

}  // namespace OrderMatcher
