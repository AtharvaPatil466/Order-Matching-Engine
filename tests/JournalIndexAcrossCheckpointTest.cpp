// JournalIndexAcrossCheckpointTest — Journal::lastIndex() is the log index of
// the entry most recently appended: 1 for the first record a journal ever held,
// plus 1 per record, never reused or renumbered.

#include "Journal.h"
#include "TempPath.h"

#include <cassert>
#include <cstdio>
#include <string>

using namespace OrderMatcher;

namespace {

void append(Journal& j, uint64_t id) {
    j.logAddOrder(id, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
}

// Appended but still batched, committed, and after a restart: the same number.
void testNeverCheckpointed() {
    const std::string path = uniqueTempPath("journal_index_plain.wal");
    std::remove(path.c_str());
    {
        Journal j(path, Journal::SyncPolicy::GroupCommit, 4);
        j.setMaxCommitDelay(std::chrono::hours(1));   // only the count commits
        assert(j.lastIndex() == 0 && "an empty journal has no last record");
        for (uint64_t i = 1; i <= 10; ++i) {
            append(j, i);
            assert(j.lastIndex() == i);
        }
        assert(j.pendingEntries() == 2 && "the last two are batched, and were counted");
        j.flush();
        assert(j.lastIndex() == 10);
    }
    {
        Journal j(path, Journal::SyncPolicy::Immediate, 1);
        assert(j.lastIndex() == 10 && "a restart continues the index");
        append(j, 11);
        assert(j.lastIndex() == 11);
    }
    std::remove(path.c_str());
}

}  // namespace

int main() {
    testNeverCheckpointed();
    std::puts("JournalIndexAcrossCheckpointTest passed");
    return 0;
}
