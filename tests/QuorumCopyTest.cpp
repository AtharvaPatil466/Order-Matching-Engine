// The primary's files on their way to a node that lacks what a checkpoint
// dropped (include/QuorumCopy.h): what arrives is the primary's journal through
// a committed record and its whole report store, or the node's own files are as
// they were and nothing is left beside them.

#include "QuorumCopy.h"
#include "ReplicationTestNode.h"

#include <csignal>
#include <sys/resource.h>

using namespace repltest;

namespace {

std::string get(const std::string& path) {
    std::string out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return "(none)";
    char buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) out.append(buf, n);
    std::fclose(f);
    return out;
}
void put(const std::string& path, const std::string& text) {
    FILE* f = std::fopen(path.c_str(), "wb");
    assert(f && std::fwrite(text.data(), 1, text.size(), f) == text.size());
    std::fclose(f);
}
bool absent(const std::string& path) { return ::access(path.c_str(), F_OK) != 0; }

// A primary with a checkpoint over 40 records, 60 after it, and a store longer
// than one CopyData; a node with 5 records of its own and another store.
struct Files {
    std::string from = freshPath("copy_from"), to = freshPath("copy_to");
    std::string fromStore = from + ".store", toStore = to + ".store";
    std::string mine, myStore = "its own reports";
    std::unique_ptr<Journal> primary;
    Files() {
        primary = std::make_unique<Journal>(from);
        for (uint64_t i = 1; i <= 40; ++i) addOrder(*primary, i);
        primary->flush();
        assert(primary->prepareRewrite(image, primary->lastPosition()) && primary->commitRewrite());
        for (uint64_t i = 41; i <= 100; ++i) addOrder(*primary, i);
        primary->flush();
        std::string s(300'000, 'r');
        for (size_t i = 0; i < s.size(); i += 97) s[i] = static_cast<char>('a' + i % 26);
        put(fromStore, s);
        {
            Journal j(to);
            for (uint64_t i = 1; i <= 5; ++i) addOrder(j, i);
        }
        put(toStore, myStore);
        mine = get(to);
    }
    ~Files() {
        removeJournal(from);
        removeJournal(to);
        ::unlink(fromStore.c_str());
        ::unlink(toStore.c_str());
    }
    CopySource open(uint64_t committed, bool witness = false) {
        std::string err;
        auto s = CopySource::open(from, witness ? "" : fromStore, 1, committed, err);
        if (!s) std::printf("open: %s\n", err.c_str());
        assert(s);
        return std::move(*s);
    }
    void untouched() const {
        assert(get(to) == mine && get(toStore) == myStore);
        assert(absent(to + ".copy") && absent(toStore + ".copy"));
    }
};

std::vector<uint8_t> payload(CopySource& s) {
    std::string err;
    const auto frame = s.next(err);
    assert(!frame.empty() && err.empty());
    return {frame.begin() + repl::kFrameHeaderBytes, frame.end()};
}

void theWholeOfBothFiles() {
    Files f;
    CopySource from = f.open(70);
    assert(from.begin().covered.index == 40 && from.begin().through.index == 70);
    // The journal goes on, and is even replaced, while it is read.
    addOrder(*f.primary, 101);
    f.primary->flush();
    assert(f.primary->prepareRewrite(image, f.primary->lastPosition()) && f.primary->commitRewrite());
    std::string err;
    {
        CopyTarget to(f.to, f.toStore, from.begin());
        while (!from.done()) {
            assert(!to.whole());
            assert(to.write(payload(from), err));
        }
        assert(to.whole() && to.received() == from.total() && to.check(err));
        assert(get(f.to) == f.mine);   // not before install()
        assert(to.install(err));
    }
    Journal j(f.to);
    assert(!j.recoveryFailed() && j.lastIndex() == 70 && j.lastPosition().term == 1);
    assert(logOf(f.to).size() == 30 && get(f.toStore) == get(f.fromStore));
    assert(absent(f.to + ".copy") && absent(f.toStore + ".copy"));
    std::puts("theWholeOfBothFiles passed");
}

void aCheckpointWithNothingAfterIt() {
    Files f;
    CopySource from = f.open(10);   // it covers more than is known to be committed
    assert(from.begin().through.index == 40);
    CopyTarget to(f.to, "", from.begin());   // a witness: no store
    std::string err;
    while (!to.whole()) {
        auto bytes = payload(from);
        bytes.resize(std::min<size_t>(bytes.size(), from.begin().journalBytes - to.received()));
        assert(to.write(bytes, err));
    }
    assert(to.check(err) && to.install(err));
    Journal j(f.to);
    assert(j.lastIndex() == 40 && get(f.toStore) == f.myStore);
    std::puts("aCheckpointWithNothingAfterIt passed");
}

void notWhatItSaidItWas() {
    std::string err;
    {   // a journal that lost a byte on the way
        Files f;
        CopySource from = f.open(70, true);
        CopyTarget to(f.to, "", from.begin());
        auto bytes = payload(from);
        bytes[bytes.size() / 2] ^= 0x10;
        assert(to.write(bytes, err) && to.whole() && !to.check(err));
        assert(err.find("not whole") != std::string::npos);
    }
    {   // another record than it named
        Files f;
        CopySource from = f.open(70, true);
        repl::CopyBegin lie = from.begin();
        lie.through.term = 2;
        CopyTarget to(f.to, "", lie);
        assert(to.write(payload(from), err) && to.whole() && !to.check(err));
    }
    {   // more bytes than it named
        Files f;
        {
            CopySource from = f.open(70, true);
            repl::CopyBegin lie = from.begin();
            lie.journalBytes -= 1;
            CopyTarget to(f.to, "", lie);
            err.clear();
            assert(!to.write(payload(from), err) && err.find("more than it said") != std::string::npos);
        }
        f.untouched();
    }
    std::puts("notWhatItSaidItWas passed");
}

// A disk that takes the journal and half of the store.
void aDiskThatIsFull() {
    std::signal(SIGXFSZ, SIG_IGN);
    Files f;
    rlimit before{};
    assert(::getrlimit(RLIMIT_FSIZE, &before) == 0);
    {
        CopySource from = f.open(70);
        CopyTarget to(f.to, f.toStore, from.begin());
        const rlimit small{200'000, before.rlim_max};
        assert(::setrlimit(RLIMIT_FSIZE, &small) == 0);
        std::string err;
        bool took = true;
        while (took && !from.done()) took = to.write(payload(from), err);
        assert(::setrlimit(RLIMIT_FSIZE, &before) == 0);
        assert(!took && !to.whole() && err.find("writing the copy") != std::string::npos);
    }
    f.untouched();
    std::puts("aDiskThatIsFull passed");
}

void aStoreThatIsNotThere() {
    Files f;
    std::string err;
    assert(!CopySource::open(f.from, f.from + ".nowhere", 1, 70, err));
    assert(err.find("report store") != std::string::npos);
    std::puts("aStoreThatIsNotThere passed");
}

void theFrames() {
    using namespace repl;
    const CopyBegin b{4, {40, 2}, {70, 3}, 9000, 300'000};
    const auto payloadOf = [](const std::vector<uint8_t>& f) {
        return std::vector<uint8_t>(f.begin() + kFrameHeaderBytes, f.end());
    };
    CopyBegin got;
    assert(decode(payloadOf(encode(b)), got) && got.term == 4 && got.covered.index == 40 && got.covered.term == 2 &&
           got.through.index == 70 && got.through.term == 3 && got.journalBytes == 9000 && got.storeBytes == 300'000);
    CopyBegin backwards = b;
    backwards.through.index = 39;
    assert(!decode(payloadOf(encode(backwards)), got) && "it ends before its checkpoint");
    CopyBegin empty = b;
    empty.journalBytes = 3;
    assert(!decode(payloadOf(encode(empty)), got) && "a file without a header");
    auto cut = payloadOf(encode(b));
    cut.pop_back();
    assert(!decode(cut, got));
    assert(maxPayload(static_cast<uint16_t>(FrameType::CopyData)) == kMaxCopyBytes &&
           maxPayload(static_cast<uint16_t>(FrameType::TellBlank) + 1) == 0);
    std::puts("theFrames passed");
}

}  // namespace

int main() {
    theWholeOfBothFiles();
    aCheckpointWithNothingAfterIt();
    notWhatItSaidItWas();
    aDiskThatIsFull();
    aStoreThatIsNotThere();
    theFrames();
    std::puts("QuorumCopyTest passed");
}
