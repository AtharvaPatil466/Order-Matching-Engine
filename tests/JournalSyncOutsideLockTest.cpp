// A commit whose disk sync runs outside the append lock (Journal::beginSync,
// runSync, settleSync): what is appended during it, what a failure of it cuts,
// and that nothing is durable before its own sync.

#include "Journal.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#undef NDEBUG
#include <cassert>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

using namespace OrderMatcher;

namespace {

void add(Journal& j, OrderId id) {
    j.logAddOrder(id, 1, 1, Side::Buy, 100, 10, OrderType::Limit);
}

// While it lives, the descriptor open on `path` is a pipe, which no sync takes.
struct SyncFails {
    explicit SyncFails(const std::string& path) {
        struct stat want{}, st{};
        assert(::stat(path.c_str(), &want) == 0);
        for (int i = 3; i < 256 && fd < 0; ++i)
            if (::fstat(i, &st) == 0 && st.st_ino == want.st_ino && st.st_dev == want.st_dev) fd = i;
        assert(fd >= 0);
        kept = ::dup(fd);
        int p[2];
        assert(::pipe(p) == 0 && ::dup2(p[1], fd) == fd);
        ::close(p[0]);
        ::close(p[1]);
    }
    ~SyncFails() {
        ::dup2(kept, fd);
        ::close(kept);
    }
    int fd{-1}, kept{-1};
};

// Appended while a sync runs: in memory, not durable, in the next sync.
void appendsJoinTheNextSync(const std::string& path) {
    {
        Journal j(path, Journal::SyncPolicy::GroupCommit, 2);
        j.commitOnlyWhenAsked(true);
        for (OrderId id = 1; id <= 5; ++id) add(j, id);
        assert(j.pendingEntries() == 5 && j.durableIndex() == 0 && "an append committed unasked");
        assert(!j.runningSync());
        assert(j.beginSync() && j.syncRunning() && j.runningSync());
        assert(!j.beginSync() && "two syncs at once");
        add(j, 6);
        add(j, 7);
        assert(j.lastIndex() == 7 && "a record being synced was counted twice");
        assert(j.durableIndex() == 0 && !j.commitDue());
        j.runSync();
        assert(!j.runningSync() && "an ended sync, or the next one, would be waited for");
        assert(j.durableIndex() == 0 && "durable before it was settled under the lock");
        j.settleSync();
        assert(j.durableIndex() == 5 && j.lastIndex() == 7 && j.pendingEntries() == 2);
        // flush() settles a sync another thread is still running.
        assert(j.beginSync());
        add(j, 8);
        std::thread disk([&] { j.runSync(); });
        j.flush();
        disk.join();
        assert(j.durableIndex() == 8 && j.pendingEntries() == 0 && !j.beginSync());
    }
    Journal back(path, Journal::SyncPolicy::GroupCommit, 2);
    const auto all = back.readAll(true, true);
    assert(all.size() == 8);
    for (size_t i = 0; i < all.size(); ++i) assert(all[i].orderId == i + 1 && all[i].logIndex == i + 1);
}

// A sync the disk refuses: its records are cut, those appended during it are
// held, neither is durable, and the file ends at the last good sync.
void aFailedSyncCutsOnlyItsOwn(const std::string& path) {
    {
        Journal j(path, Journal::SyncPolicy::GroupCommit, 64);
        j.commitOnlyWhenAsked(true);
        add(j, 1);
        assert(j.beginSync());
        j.runSync();
        j.settleSync();
        add(j, 2);
        add(j, 3);
        assert(j.beginSync());
        add(j, 4);
        {
            SyncFails disk(path);   // for this sync only
            j.runSync();
        }
        assert(!j.halted() && "halted off the lock");
        j.settleSync();
        assert(j.halted() && j.durableIndex() == 1 && j.pendingEntries() == 3 && j.lastIndex() == 4);
        assert(!j.beginSync());
        j.flush();
        assert(j.durableIndex() == 1);
    }
    Journal back(path, Journal::SyncPolicy::GroupCommit, 64);
    assert(back.readAll(true, true).size() == 1);
}

// Four workers, each syncing at its step ends as the order port has them do,
// with checkpoints swapping the file under them: at each, the step's records
// are durable, and the file then holds every order once, in log order.
void everyWorkersStepIsDurable(const std::string& path) {
    constexpr OrderId kOrders = 400;
    {
        MatchingEngine engine;
        for (SymbolId s = 0; s < 8; ++s) engine.addSymbol(s);
        assert(engine.enableJournal(path, Journal::SyncPolicy::GroupCommit));
        std::atomic<int> steps{0}, early{0};
        engine.setStepEndHook([&](size_t) {
            const uint64_t last = engine.stepRecords().last;
            if (!engine.syncJournalForReports() || engine.durableIndex() < last) early.fetch_add(1);
            steps.fetch_add(1);
        });
        engine.startAsync(4);
        for (OrderId id = 1; id <= kOrders; ++id) {
            assert(engine.submitOrder(SymbolId(id % 8), id, 1, Side::Buy, Price(10000 - id), 10,
                                      OrderType::Limit)
                       .isAccepted());
            if (id % 100 == 0) engine.checkpoint();
        }
        engine.waitForDrain();
        engine.stopAsync();
        assert(steps.load() >= int(kOrders) && early.load() == 0 &&
               "a step ended before its records were durable");
        assert(engine.getJournal()->pendingEntries() == 0);
    }
    MatchingEngine back;
    for (SymbolId s = 0; s < 8; ++s) back.addSymbol(s);
    assert(back.enableJournal(path, Journal::SyncPolicy::GroupCommit));
    back.replayJournal();
    size_t resting = 0;
    for (SymbolId s = 0; s < 8; ++s)
        back.getOrderBook(s)->forEachOrder([&](const Order&) { ++resting; });
    assert(resting == kOrders);
}

}  // namespace

int main() {
    const std::string path = uniqueTempPath("sync_outside_lock.wal");
    std::filesystem::remove(path);
    // io_uring syncs by itself and refuses beginSync(); the engine's half holds there too.
    const bool ring = Journal(path, Journal::SyncPolicy::GroupCommit, 2).usesRing();
    if (ring) std::puts("io_uring: the split commit is not used, its two cases skipped");
    for (void (*test)(const std::string&) :
         {appendsJoinTheNextSync, aFailedSyncCutsOnlyItsOwn, everyWorkersStepIsDurable}) {
        if (ring && test != everyWorkersStepIsDurable) continue;
        std::filesystem::remove(path);
        test(path);
    }
    std::filesystem::remove(path);
    std::puts("JournalSyncOutsideLockTest passed");
}
