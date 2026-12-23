// JournalIndexAcrossCheckpointTest — Journal::lastIndex() is the log index of
// the entry most recently appended: 1 for the first record a journal ever held,
// plus 1 per record, never reused or renumbered, across batches, refused
// commits, checkpoints, restarts and kill -9.
//
// JournalEntry::sequenceNumber counts from 1 in each file and a checkpoint
// renumbers its records, so before format v4 a restart after a checkpoint
// began the numbers again and one number named two records.
//
// The journal-level cases append order id = the index the record must get, so
// any file can be checked with no other bookkeeping: every log record in it
// must have orderId == logIndex.

#include "Journal.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace OrderMatcher;

namespace {

void append(Journal& j, uint64_t id) {
    j.logAddOrder(id, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
}

void appendNext(Journal& j) { append(j, j.lastIndex() + 1); }

// `resting` checkpoint records: what they hold does not matter here.
auto image(int resting) {
    return [resting](Journal& snap) {
        for (int i = 1; i <= resting; ++i)
            snap.logSnapshot(static_cast<OrderId>(1000000 + i), 7, 1, Side::Buy, 10000, 10,
                             OrderType::Limit);
    };
}

// Every log record in the file carries the index it was appended with, and the
// strict read, which refuses a gap or a repeat, keeps all of them.
uint64_t checkFile(const std::string& path) {
    Journal j(path);
    assert(!j.recoveryFailed());
    const auto entries = j.readAll(true, true);
    assert(entries.size() == j.readAll(true, false).size());
    for (const auto& e : entries)
        if (e.logIndex != 0) assert(e.orderId == e.logIndex && "a record changed its index");
    return j.lastIndex();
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

// Checkpoints of every shape — larger and smaller than the log they replace,
// empty, with a tail carried over — each followed by a restart.
void testCheckpointsAndRestarts() {
    const std::string path = uniqueTempPath("journal_index_ckpt.wal");
    std::remove(path.c_str());
    uint64_t expected = 0;
    const int resting[] = {3, 40, 0, 1, 0, 12};
    const int tail[]    = {0, 5, 0, 2, 4, 1};
    for (int round = 0; round < 6; ++round) {
        Journal j(path, Journal::SyncPolicy::GroupCommit, 4);
        assert(!j.recoveryFailed());
        assert(j.lastIndex() == expected && "a restart after a checkpoint reused an index");
        for (int i = 0; i < 7; ++i) appendNext(j);
        assert(j.prepareRewrite(image(resting[round]), j.lastPosition()));
        for (int i = 0; i < tail[round]; ++i) appendNext(j);
        expected += 7 + static_cast<uint64_t>(tail[round]);
        assert(j.commitRewrite(static_cast<uint64_t>(tail[round])));
        assert(j.lastIndex() == expected && "the checkpoint renumbered the log");
        if (round % 2) {   // and records after it, in the same process
            appendNext(j);
            assert(j.lastIndex() == ++expected);
        }
        j.flush();
        assert(checkFile(path) == expected);
    }
    {   // truncate() drops the records, not the numbers they used
        Journal j(path);
        j.truncate();
        assert(j.lastIndex() == expected);
    }
    {
        Journal j(path);
        assert(j.lastIndex() == expected && "truncate gave the indexes out again");
        appendNext(j);
        j.flush();
    }
    assert(checkFile(path) == expected + 1);
    std::remove(path.c_str());
}

// A checkpoint that does not account for every entry would drop one and give
// its index to another record after a restart. It is refused.
void testCheckpointMissingAnEntryIsRefused() {
    const std::string path = uniqueTempPath("journal_index_missing.wal");
    std::remove(path.c_str());
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        for (int i = 0; i < 5; ++i) appendNext(j);
        assert(j.prepareRewrite(image(2), j.lastPosition()));
        appendNext(j);
        assert(!j.commitRewrite(0) && "a record appended since was discarded");
        assert(!j.halted() && j.lastIndex() == 6);
        appendNext(j);
    }
    assert(checkFile(path) == 7);
    std::remove(path.c_str());
}

// The engine's own checkpoints, taken while its workers append: afterwards the
// index counts every record appended in the journal's life.
void testEngineCheckpointsUnderLoad() {
    const std::string path = uniqueTempPath("journal_index_engine.wal");
    std::remove(path.c_str());
    uint64_t appended = 0;
    uint64_t nextId = 1;
    for (int life = 0; life < 3; ++life) {
        MatchingEngine e;
        e.addSymbol(0);
        e.addSymbol(1);
        assert(e.enableJournal(path));
        e.replayJournal();
        assert(e.getJournal()->lastIndex() == appended && "a restart lost count of the log");
        e.startAsync(2);
        std::atomic<bool> done{false};
        std::thread checkpoints([&] {
            do e.checkpoint(); while (!done.load());
        });
        for (int i = 0; i < 2000; ++i, ++nextId)
            e.submitOrder(static_cast<SymbolId>(i % 2), nextId, 1 + i % 5,
                          i % 4 < 2 ? Side::Buy : Side::Sell, 10000 + (i % 7), 10,
                          OrderType::Limit);
        e.waitForDrain();
        done.store(true);
        checkpoints.join();
        e.stop();
        appended += e.getJournal()->entriesAppended();
        assert(e.getJournal()->lastIndex() == appended);
    }
    {
        Journal j(path);
        assert(j.readAll(true, true).size() == j.readAll(true, false).size());
        assert(j.lastIndex() == appended);
    }
    std::remove(path.c_str());
}

// kill -9 at any moment of appending and checkpointing. What the child reported
// (each append is durable when it returns) is in the file under its index.
void testKillBetweenCheckpoints() {
    const std::string path = uniqueTempPath("journal_index_kill.wal");
    std::remove(path.c_str());
    uint64_t reported = 0;
    for (int round = 0; round < 8; ++round) {
        int fds[2];
        assert(::pipe(fds) == 0);
        const pid_t pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            ::close(fds[0]);
            Journal j(path, Journal::SyncPolicy::Immediate, 1);
            const auto report = [&] {
                const uint64_t index = j.lastIndex();
                if (::write(fds[1], &index, sizeof index) != sizeof index) ::_exit(3);
            };
            for (int n = 0;; ++n) {
                for (int i = 0; i < 5; ++i) { appendNext(j); report(); }
                if (!j.prepareRewrite(image(n % 9), j.lastPosition())) ::_exit(4);
                const uint64_t tail = static_cast<uint64_t>(n % 3);
                for (uint64_t i = 0; i < tail; ++i) { appendNext(j); report(); }
                if (!j.commitRewrite(tail)) ::_exit(5);
            }
        }
        ::close(fds[1]);
        // Let it get some way, then kill it wherever it is.
        uint64_t index = 0;
        for (int n = 0; n < 20 + 7 * round; ++n) {
            const ssize_t got = ::read(fds[0], &index, sizeof index);
            assert(got == sizeof index && "the child stopped by itself");
            assert(index == reported + 1 && "an index was skipped or given out twice");
            reported = index;
        }
        ::kill(pid, SIGKILL);
        while (::read(fds[0], &index, sizeof index) == sizeof index) {
            assert(index == reported + 1);
            reported = index;
        }
        ::close(fds[0]);
        int status = 0;
        assert(::waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
        const uint64_t onDisk = checkFile(path);
        // The one append that was in flight may have landed unreported.
        assert(onDisk == reported || onDisk == reported + 1);
        reported = onDisk;
    }
    std::remove(path.c_str());
}

// A write the disk refuses halfway through a record halts the journal and is
// cut. The indexes it had assigned were never records; a restart continues from
// the last one that is, with no gap.
void testRefusedWriteLeavesNoGap() {
    const std::string path = uniqueTempPath("journal_index_efbig.wal");
    std::remove(path.c_str());
    {
        Journal j(path);
        for (int i = 0; i < 9; ++i) appendNext(j);
        assert(j.rewriteAtomically(image(2)));
    }
    const pid_t pid = ::fork();
    assert(pid >= 0);
    if (pid == 0) {
        ::signal(SIGXFSZ, SIG_IGN);
        Journal j(path, Journal::SyncPolicy::GroupCommit, 4);
        j.setMaxCommitDelay(std::chrono::hours(1));
        for (int i = 0; i < 4; ++i) appendNext(j);   // committed: 10..13
        j.flush();   // on io_uring the batch may still be in flight, and uncounted
        const rlim_t limit = j.bytesOnDisk() + 2 * sizeof(JournalEntry) + 10;
        const struct rlimit rl{limit, limit};
        if (::setrlimit(RLIMIT_FSIZE, &rl) != 0) ::_exit(3);
        for (int i = 0; i < 4; ++i) appendNext(j);   // refused as a batch
        j.flush();
        ::_exit(j.halted() ? 0 : 4);
    }
    int status = 0;
    assert(::waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    {
        Journal j(path);
        if (j.lastIndex() != 13)
            std::printf("  after the restart: index %llu, expected 13\n",
                        static_cast<unsigned long long>(j.lastIndex()));
        assert(j.lastIndex() == 13 && "the refused batch's indexes were kept");
        appendNext(j);
        j.flush();
    }
    assert(checkFile(path) == 14);
    std::remove(path.c_str());
}

}  // namespace

int main() {
    testNeverCheckpointed();
    testCheckpointsAndRestarts();
    testCheckpointMissingAnEntryIsRefused();
    testEngineCheckpointsUnderLoad();
    testKillBetweenCheckpoints();
    testRefusedWriteLeavesNoGap();
    std::puts("JournalIndexAcrossCheckpointTest passed");
    return 0;
}
