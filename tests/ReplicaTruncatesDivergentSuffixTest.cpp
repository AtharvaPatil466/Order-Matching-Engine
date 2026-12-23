// ReplicaTruncatesDivergentSuffixTest — a replica cuts the records its primary
// does not have (docs/HighAvailability.md 5.2, 5.5): only those, never into its
// checkpoint, and durably before anything is written after them. The process is
// killed at each step of a cut, and the order of the cut, its sync and the next
// write is read off the system calls themselves.

#include "ReplicationTestNode.h"
#include "StructuredLog.h"

#include <csignal>
#include <cstdarg>
#include <cstdlib>
#include <dlfcn.h>
#include <sys/wait.h>

#ifdef __APPLE__
#define OB_NOTHROW
#else
#define OB_NOTHROW noexcept
#endif

using namespace repltest;

// ── The system calls of a cut, recorded and passed on ───────────────────────

namespace {
std::atomic<bool> recording{false};
std::vector<std::string> calls;   // the test's one thread writes it while recording
void note(const char* what) {
    if (recording) calls.push_back(what);
}
template <typename Fn>
Fn real(const char* name) {
    return reinterpret_cast<Fn>(::dlsym(RTLD_NEXT, name));
}
}  // namespace

extern "C" int ftruncate(int fd, off_t size) OB_NOTHROW {
    note("cut");
    return real<int (*)(int, off_t)>("ftruncate")(fd, size);
}
extern "C" ssize_t write(int fd, const void* data, size_t n) {
    note("write");
    return real<ssize_t (*)(int, const void*, size_t)>("write")(fd, data, n);
}
#ifdef __APPLE__
extern "C" int fcntl(int fd, int cmd, ...) {
    va_list args;
    va_start(args, cmd);
    void* arg = va_arg(args, void*);
    va_end(args);
    if (cmd == F_FULLFSYNC) note("sync");
    return real<int (*)(int, int, ...)>("fcntl")(fd, cmd, arg);
}
#else
extern "C" int fdatasync(int fd) {
    note("sync");
    return real<int (*)(int)>("fdatasync")(fd);
}
#endif

namespace {

struct AtStep : StructuredSink {
    std::function<void(const std::string&)> fn;
    explicit AtStep(std::function<void(const std::string&)> f) : fn(std::move(f)) { setObSink(this); }
    ~AtStep() override { setObSink(nullptr); }
    void log(const LogEvent& e) override {
        if (e.name != "journal.cut") return;
        for (const auto& [key, value] : e.fields)
            if (key == "step") fn(value);
    }
};

// Records 1..n of `term`, whose order ids tell who wrote them.
void grow(Journal& j, uint64_t term, uint64_t upTo, uint64_t writer) {
    assert(j.setTerm(term));
    while (j.lastIndex() < upTo) addOrder(j, writer * 1000 + j.lastIndex() + 1);
    j.flush();
}

// The primary's: 1..3 of term 1, 4..6 of term 2.
const std::vector<JournalEntry>& primaryLog() {
    static std::vector<JournalEntry> log;
    if (!log.empty()) return log;
    const std::string path = freshPath("cut_primary");
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        grow(j, 1, 3, 1);
        grow(j, 2, 6, 2);
    }
    log = logOf(path);
    removeJournal(path);
    return log;
}

// The replica's: the same 1..3, then 4..8 of term 1, which nobody else has.
void divergent(const std::string& path) {
    removeJournal(path);
    const auto theirs = primaryLog();
    Journal j(path, Journal::SyncPolicy::Immediate);
    std::string err;
    assert(j.appendReplicated({theirs.data(), 3}, err));
    grow(j, 1, 8, 9);
}

void resync(Journal& j, const std::vector<JournalEntry>& theirs) {
    std::string err;
    assert(j.setTerm(2));
    if (j.lastIndex() > 3 && j.lastPosition().term == 1) assert(j.truncateTo(3, err));
    const size_t have = j.lastIndex();
    assert(j.appendReplicated({theirs.data() + have, theirs.size() - have}, err));
}

void assertIs(const std::string& path, const std::vector<JournalEntry>& theirs) {
    const auto mine = logOf(path);
    assert(mine.size() == theirs.size());
    for (size_t i = 0; i < mine.size(); ++i) assert(sameRecord(mine[i], theirs[i]));
}

void cutsOnlyWhatItMay() {
    const std::string path = freshPath("cut");
    divergent(path);
    std::string err;
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        assert(!j.truncateTo(9, err) && err.find("ends at record 8") != std::string::npos);
        assert(j.truncateTo(8, err) && j.lastIndex() == 8);
        assert(j.truncateTo(3, err));
        assert(j.lastIndex() == 3 && j.lastPosition().term == 1 && j.durableIndex() == 3);
        assert(j.bytesOnDisk() == sizeof(JournalFileHeader) + 3 * sizeof(JournalEntry));
        resync(j, primaryLog());
        assert(j.lastIndex() == 6 && j.durableIndex() == 6);
    }
    assertIs(path, primaryLog());

    {   // Into a checkpoint: refused. Up to it: the covered position is left.
        Journal j(path, Journal::SyncPolicy::Immediate);
        assert(j.rewriteAtomically(image));
        grow(j, 2, 9, 2);
        assert(!j.truncateTo(5, err) && err.find("reach into the checkpoint") != std::string::npos);
        assert(j.lastIndex() == 9);
        assert(j.truncateTo(6, err) && j.lastIndex() == 6 && j.lastPosition().term == 2);
        grow(j, 3, 8, 3);
        assert(j.lastIndex() == 8);
    }
    {
        Journal j(path);
        const auto all = j.readAll(true, true);
        assert(!j.recoveryFailed() && all.size() == 5 && all[3].logIndex == 7 && all[3].term == 3);
    }
    {   // Everything, in a journal that never had a checkpoint.
        divergent(path);
        Journal j(path, Journal::SyncPolicy::Immediate);
        assert(j.truncateTo(0, err) && j.lastIndex() == 0 && j.lastPosition().term == 0);
        resync(j, primaryLog());
    }
    assertIs(path, primaryLog());
    removeJournal(path);
}

void theCutIsSyncedBeforeTheNextWrite() {
    const std::string path = freshPath("cut_order");
    divergent(path);
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        calls.clear();
        recording = true;
        resync(j, primaryLog());
        recording = false;
    }
    std::string order;
    bool cut = false;
    for (const std::string& c : calls) {
        if (c == "cut") cut = true;
        if (cut) order += c + " ";
    }
    std::printf("after the cut: %s\n", order.c_str());
#if !defined(OB_HAVE_LIBURING)
    assert(order.starts_with("cut sync write sync") && "a record was written behind a cut a crash can undo");
#else
    assert(order.starts_with("cut sync") && "the cut was not synced");
#endif
    assertIs(path, primaryLog());
    removeJournal(path);
}

// Killed at each step, and again on the way back up.
void aKillAtAnyStepLeavesALogSomeNodeWrote() {
    const std::string path = freshPath("cut_kill");
    const auto theirs = primaryLog();
    for (const std::string where : {"begin", "truncated", "durable"}) {
        divergent(path);
        const pid_t child = ::fork();
        assert(child >= 0);
        if (child == 0) {
            Journal j(path, Journal::SyncPolicy::Immediate);
            AtStep at([&](const std::string& step) {
                if (step == where) ::kill(::getpid(), SIGKILL);
            });
            resync(j, theirs);
            ::_exit(4);
        }
        int status = 0;
        assert(::waitpid(child, &status, 0) == child && WIFSIGNALED(status));
        const auto left = logOf(path);
        assert(left.size() == (where == "begin" ? 8u : 3u));
        {
            Journal j(path, Journal::SyncPolicy::Immediate);
            assert(!j.recoveryFailed());
            resync(j, theirs);
        }
        assertIs(path, theirs);
        std::printf("killed at '%s': ok\n", where.c_str());
    }
    removeJournal(path);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    cutsOnlyWhatItMay();
    theCutIsSyncedBeforeTheNextWrite();
    aKillAtAnyStepLeavesALogSomeNodeWrote();
    std::puts("ReplicaTruncatesDivergentSuffixTest passed");
    return 0;
}
