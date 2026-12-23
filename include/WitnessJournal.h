#pragma once
// WitnessJournal — the journal of a node that keeps no books (--journal-only,
// docs/HighAvailability.md §5.6). It is opened as a replica's is, by the rules
// of JournalBoot.h, but nothing is replayed: there is nothing to replay into.

#include "DurableFile.h"
#include "MatchingEngine.h"

#include <cerrno>
#include <cstring>
#include <string>

namespace OrderMatcher {

// Opens `path` as the journal of `engine`, which stays empty. The standby mark
// refuses a later start of this file without --peers, which would write alone in
// a quorum's term. The term file is QuorumNode's to read.
inline bool openWitnessJournal(MatchingEngine& engine, const std::string& path,
                               Journal::SyncPolicy policy, std::string& err) {
    if (!engine.enableJournal(path, policy)) {
        err = "the journal " + path + " could not be opened safely (see the [Journal] message above)";
        return false;
    }
    Journal& journal = *engine.getJournal();
    if (journal.formatVersion() < JOURNAL_FORMAT_CURRENT) {
        err = path + " is in format v3, which has no terms: move it aside, and the primary sends it all";
        return false;
    }
    const std::string mark = path + ".standby";
    if (const char* what = replaceFileDurably(mark, "ob-standby v1\n")) {
        err = "standby mark " + mark + ": " + what + ": " + std::strerror(errno);
        return false;
    }
    journal.cutTornTail();
    if (journal.halted()) {
        err = "could not cut the torn tail of " + path + " (see the [Journal] message above)";
        return false;
    }
    return true;
}

}  // namespace OrderMatcher
