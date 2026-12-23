// TermStoreTest — the node's term never goes back: not across a restart, not
// across a crash at any step of storing it, and not because a damaged file was
// read as a lower number. And what the boot does with it.

#include "JournalBoot.h"
#include "TempPath.h"
#include "TermStore.h"

#include <cassert>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace OrderMatcher;
namespace fs = std::filesystem;

namespace {

std::string textOf(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

uint64_t loaded(const std::string& path) {
    TermStore s(path);
    std::string error;
    const bool ok = s.load(error);
    if (!ok) std::printf("  %s\n", error.c_str());
    assert(ok);
    return s.term();
}

bool refuses(const std::string& path) {
    TermStore s(path);
    std::string error;
    const bool ok = s.load(error);
    assert(ok || error.find(path) != std::string::npos);
    return !ok;
}

void storesAndNeverLowers(const std::string& path) {
    std::string error;
    {
        TermStore s(path);
        assert(s.load(error) && s.term() == 0 && "no file is a node with no term yet");
        assert(!s.advanceTo(0, error));
        assert(s.advanceTo(1, error) && s.term() == 1);
        assert(s.advanceTo(1, error) && "the same term again is not a change");
        assert(s.advanceTo(7, error));
        assert(!s.advanceTo(6, error) && s.term() == 7);
    }
    assert(loaded(path) == 7);
    {   // A term that could not be stored may not be used.
        TermStore s(path);
        assert(s.load(error));
        fs::create_directory(path + ".tmp");   // the temporary file cannot be created
        assert(!s.advanceTo(8, error) && s.term() == 7);
        fs::remove(path + ".tmp");
        assert(s.advanceTo(8, error));
    }
    assert(loaded(path) == 8);
    {   // Nor one whose rename fails: a directory in the way.
        const std::string dir = path + ".dir";
        fs::create_directory(dir);
        TermStore s(dir);
        assert(!s.load(error) && "a directory is not a term file");
        assert(!s.advanceTo(1, error) && s.term() == 0);
        fs::remove(dir);
        fs::remove(dir + ".tmp");
    }
}

// The vote lives in the same line: one a term, and a restart remembers it.
void keepsTheVote(const std::string& path) {
    std::remove(path.c_str());
    std::string error;
    {
        TermStore s(path);
        assert(s.load(error) && s.advanceTo(1, error) && s.votedFor().empty());
        assert(textOf(path).starts_with("ob-term v1 term=1 crc=") && "a term alone is a phase 1 file");
        assert(!s.advanceTo(1, error, "b") && "whether it voted in this term is not known");
        assert(s.advanceTo(2, error, "node b") && s.votedFor() == "node b");
        assert(s.advanceTo(2, error, "node b") && s.advanceTo(2, error) && "the same again");
        assert(!s.advanceTo(2, error, "c") && error.find("went to node b") != std::string::npos);
    }
    TermStore s(path);
    assert(s.load(error) && s.term() == 2 && s.votedFor() == "node b");
    assert(!s.advanceTo(2, error, "c") && "a restart forgot the vote");
    assert(s.advanceTo(3, error) && s.votedFor().empty());
    for (const char* odd : {"x crc=00000000", " vote=", "a vote=b", "term=9"}) {
        assert(s.advanceTo(s.term() + 1, error, odd));
        TermStore again(path);
        assert(again.load(error) && again.term() == s.term() && again.votedFor() == odd);
    }
    const std::string widest(64, 'w');
    assert(s.advanceTo(UINT64_MAX, error, widest));
    assert(loaded(path) == UINT64_MAX);
}

// Every state a crash inside advanceTo(9) can leave, built by hand.
void everyCrashStateKeepsATerm(const std::string& path) {
    std::string error;
    std::remove(path.c_str());
    {
        TermStore s(path);
        assert(s.load(error) && s.advanceTo(9, error));
    }
    const std::string next = textOf(path);
    {
        TermStore s(path + ".other");
        assert(s.load(error) && s.advanceTo(8, error));
    }
    fs::rename(path + ".other", path);
    for (size_t n = 0; n <= next.size(); ++n) {   // the temporary file, partly written
        write(path + ".tmp", next.substr(0, n));
        assert(loaded(path) == 8);
    }
    {   // and what it left behind does not stop the next change
        TermStore s(path);
        assert(s.load(error) && s.advanceTo(9, error));
    }
    assert(loaded(path) == 9 && !fs::exists(path + ".tmp"));
}

// kill -9 a process that raises the term as fast as it can.
void killNeverLowersTheTerm(const std::string& path) {
    std::remove(path.c_str());
    uint64_t durable = 0;
    for (int round = 0; round < 10; ++round) {
        int fds[2];
        assert(::pipe(fds) == 0);
        const pid_t pid = ::fork();
        assert(pid >= 0);
        if (pid == 0) {
            ::close(fds[0]);
            TermStore s(path);
            std::string error;
            if (!s.load(error)) ::_exit(3);
            for (;;) {
                if (!s.advanceTo(s.term() + 1, error)) ::_exit(4);
                const uint64_t t = s.term();
                if (::write(fds[1], &t, sizeof t) != sizeof t) ::_exit(5);
            }
        }
        ::close(fds[1]);
        uint64_t t = 0;
        for (int n = 0; n < 5 + round; ++n) {
            assert(::read(fds[0], &t, sizeof t) == sizeof t && "the child stopped by itself");
            durable = t;
        }
        ::kill(pid, SIGKILL);
        while (::read(fds[0], &t, sizeof t) == sizeof t) durable = t;
        ::close(fds[0]);
        int status = 0;
        assert(::waitpid(pid, &status, 0) == pid && WIFSIGNALED(status));
        const uint64_t now = loaded(path);
        assert((now == durable || now == durable + 1) && "a crash lowered the term");
        durable = now;
    }
}

void damageIsRefused(const std::string& path, const std::string& vote = {}) {
    std::remove(path.c_str());
    std::string error;
    {
        TermStore s(path);
        assert(s.load(error) && (vote.empty() ? s.advanceTo(15, error) : s.advanceTo(15, error, vote)));
    }
    const std::string good = textOf(path);
    for (size_t i = 0; i < good.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            std::string bad = good;
            bad[i] = static_cast<char>(bad[i] ^ (1 << bit));
            write(path, bad);
            assert(refuses(path));
        }
        write(path, good.substr(0, i));   // cut short, empty included
        assert(refuses(path));
    }
    write(path, good + "x");
    assert(refuses(path));
    write(path, good);
    assert(loaded(path) == 15);
}

// ── The boot ────────────────────────────────────────────────────────────────

struct Boot {
    int rc;
    uint64_t term;
    uint64_t lastIndex;
};

Boot boot(const std::string& journal, bool order) {
    MatchingEngine e;
    e.addSymbol(0);
    std::string flag = "--journal", value = journal, prog = "engine";
    char* argv[] = {prog.data(), flag.data(), value.data(), nullptr};
    const int rc = bootJournal(e, 3, argv, Journal::SyncPolicy::Immediate);
    if (rc == 0 && order) {
        e.start();
        static OrderId next = 1;
        e.submitOrder(0, next++, 1, Side::Buy, 10000, 10, OrderType::Limit);
        e.stop();
    }
    return {rc, e.getJournal()->term(), e.getJournal()->lastIndex()};
}

void theBootUsesIt(const std::string& journal) {
    const std::string term = journal + ".term";
    std::remove(journal.c_str());
    std::remove(term.c_str());

    Boot b = boot(journal, true);   // a first boot
    assert(b.rc == 0 && b.term == 1 && loaded(term) == 1);
    b = boot(journal, true);
    assert(b.rc == 0 && b.term == 1);

    {   // What a promotion will do; the next boot writes under it.
        TermStore s(term);
        std::string error;
        assert(s.load(error) && s.advanceTo(3, error));
    }
    b = boot(journal, true);
    assert(b.rc == 0 && b.term == 3);
    assert(Journal(journal).readAll(true, true).back().term == 3);

    const auto refused = [&](const char* what) {
        const std::string before = textOf(journal);
        assert(boot(journal, false).rc == 1);
        assert(textOf(journal) == before && "a refused boot changed the journal");
        std::printf("  refused: %s\n", what);
    };
    const std::string good = textOf(term);
    write(term, good.substr(0, good.size() / 2));
    refused("a damaged term file");
    assert(textOf(term) == good.substr(0, good.size() / 2) && "the damage was written over");
    fs::remove(term);
    refused("a journal of term 3 with no term file");
    assert(!fs::exists(term) && "a refused boot invented a term");
    {
        TermStore s(term);
        std::string error;
        assert(s.load(error) && s.advanceTo(2, error));
    }
    refused("a journal of term 3 with a file of term 2");
    write(term, good);
    assert(boot(journal, true).rc == 0);
    std::remove(journal.c_str());
    std::remove(term.c_str());
}

}  // namespace

int main() {
    const std::string path = uniqueTempPath("term_store.term");
    std::remove(path.c_str());
    storesAndNeverLowers(path);
    everyCrashStateKeepsATerm(path);
    killNeverLowersTheTerm(path);
    damageIsRefused(path);
    damageIsRefused(path, "node-b");
    keepsTheVote(path);
    std::remove(path.c_str());
    theBootUsesIt(uniqueTempPath("term_boot.wal"));
    std::puts("TermStoreTest passed");
    return 0;
}
