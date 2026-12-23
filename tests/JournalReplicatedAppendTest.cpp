// JournalReplicatedAppendTest — the journal's half of replication:
//   * appendReplicated takes the records that continue the log and no others,
//     and keeps their index, term and bytes;
//   * durableIndex() counts what is synced, not what is batched or written;
//   * JournalTail reads records by index beside a writer and across
//     checkpoints, and says so when a checkpoint dropped the one asked for;
//   * the rewrite gate can refuse a checkpoint.

#include "Journal.h"
#include "JournalTail.h"
#include "TempPath.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace OrderMatcher;

namespace {

std::string freshPath(const char* name) {
    const std::string path = uniqueTempPath(std::string("journal_repl_") + name + ".wal");
    std::remove(path.c_str());
    return path;
}

void append(Journal& j, uint64_t id) {
    j.logAddOrder(id, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
}

void image(Journal& snap) {
    for (uint64_t i = 1; i <= 5; ++i)
        snap.logSnapshot(i, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
}

// Everything but the position in the file and the CRC over it.
bool sameRecord(JournalEntry a, JournalEntry b) {
    a.sequenceNumber = b.sequenceNumber = 0;
    a.checksum = b.checksum = 0;
    return std::memcmp(&a, &b, sizeof a) == 0;
}

std::vector<JournalEntry> logOf(const std::string& path) {
    Journal j(path);
    auto all = j.readAll(true, true);
    std::erase_if(all, [](const JournalEntry& e) { return e.logIndex == 0; });
    return all;
}

void reseal(JournalEntry& e) { e.checksum = computeCRC32(&e, offsetof(JournalEntry, checksum)); }

// Records 1-10, the last four of term 3, behind a checkpoint after the sixth,
// so their positions in the source file are not their indexes.
std::vector<JournalEntry> source(const std::string& path) {
    Journal j(path, Journal::SyncPolicy::Immediate);
    for (uint64_t i = 1; i <= 6; ++i) append(j, i);
    std::vector<JournalEntry> all = j.readAll(true, true);
    assert(j.rewriteAtomically(image));
    assert(j.setTerm(3));
    for (uint64_t i = 7; i <= 10; ++i) append(j, i);
    for (const auto& e : j.readAll(true, true)) {
        if (e.logIndex != 0) all.push_back(e);
    }
    assert(all.size() == 10 && all.back().sequenceNumber == 9 && all.back().logIndex == 10);
    return all;
}

void keepsTheRecords() {
    const std::string from = freshPath("from"), to = freshPath("to");
    const auto records = source(from);
    std::string err;
    {
        Journal j(to);   // GroupCommit: durable on return all the same
        assert(j.setTerm(3) && j.lastDigest() == 0);
        assert(j.appendReplicated(std::span(records).first(4), err));
        assert(j.durableIndex() == 4 && j.lastIndex() == 4 && j.pendingEntries() == 0);
        assert(j.appendReplicated(std::span(records).subspan(4), err));
        assert(j.durableIndex() == 10 && j.lastPosition().term == 3);
        assert(j.appendReplicated({}, err));
        Journal origin(from);
        assert(j.lastDigest() != 0 && j.lastDigest() == origin.lastDigest());
    }
    const auto kept = logOf(to);
    assert(kept.size() == records.size());
    for (size_t i = 0; i < kept.size(); ++i) assert(sameRecord(kept[i], records[i]));
    std::remove(from.c_str());
    std::remove(to.c_str());
}

void refusesWhatDoesNotContinue() {
    const std::string from = freshPath("from2"), to = freshPath("to2");
    const auto records = source(from);
    Journal j(to, Journal::SyncPolicy::Immediate);
    std::string err;
    const auto refused = [&](std::vector<JournalEntry> batch, const char* why) {
        const auto size = std::filesystem::file_size(to);
        const uint64_t last = j.lastIndex(), appended = j.entriesAppended();
        err.clear();
        const bool took = j.appendReplicated(batch, err);
        if (took || err.find(why) == std::string::npos) {
            std::printf("wanted '%s', took=%d err=%s\n", why, took, err.c_str());
            assert(false && "a record that does not continue the log was not refused");
        }
        assert(j.lastIndex() == last && j.entriesAppended() == appended && !j.halted());
        assert(std::filesystem::file_size(to) == size && "a refused batch touched the file");
    };
    refused({records[1]}, "not the next index");                              // a gap at the start
    assert(j.appendReplicated(std::span(records).first(6), err));
    refused({records[5]}, "not the next index");                              // a repeat
    refused({records[7]}, "not the next index");                              // a gap
    refused({records[6]}, "above this node's");   // term 3 is not durable here yet (invariant 5)
    assert(j.setTerm(3));
    refused({records[6], records[8]}, "not the next index");                  // a gap inside
    JournalEntry damaged = records[6];
    damaged.price += 1;
    refused({damaged}, "fails its CRC");
    assert(j.appendReplicated(std::span(records).subspan(6, 1), err));
    JournalEntry old = records[7];
    old.term = 1;
    reseal(old);
    refused({old}, "lower term");
    assert(j.appendReplicated(std::span(records).subspan(7), err) && j.lastIndex() == 10);
    append(j, 11);   // and the node's own appends go on from there, once promoted
    assert(j.lastIndex() == 11 && j.lastPosition().term == 3);
    std::remove(from.c_str());
    std::remove(to.c_str());
}

void durableIsNotAppended() {
    const std::string path = freshPath("durable");
    Journal j(path, Journal::SyncPolicy::GroupCommit, 64);
    j.setMaxCommitDelay(std::chrono::nanoseconds::max());
    for (uint64_t i = 1; i <= 10; ++i) append(j, i);
    assert(j.lastIndex() == 10 && j.durableIndex() == 0 && "a batched record is not durable");
    j.flush();
    assert(j.durableIndex() == 10);
#ifdef OB_ENABLE_FAULT_INJECTION
    auto& fi = FaultInjector::instance();
    fi.reset();
    fi.arm("journal.commit.fsync_fail", 1.0);
    append(j, 11);
    j.flush();
    assert(j.lastIndex() == 11 && j.durableIndex() == 10 && "written is not durable");
    fi.disarm();
    append(j, 12);
    j.flush();
    assert(j.durableIndex() == 12);
#endif
    assert(j.rewriteAtomically(image));
    assert(j.durableIndex() == j.lastIndex());
    std::remove(path.c_str());
}

void tailReadsAcrossCheckpoints() {
    const std::string path = freshPath("tail");
    Journal j(path, Journal::SyncPolicy::Immediate);
    JournalTail tail(path);
    std::vector<JournalEntry> got;
    std::string err;
    uint64_t term = 9;
    uint32_t digest = 9;
    assert(tail.at(0, term, digest, err) == JournalTail::Got::Ok && term == 0 && digest == 0);
    assert(tail.read(1, 1, 10, got, err) == JournalTail::Got::Unreadable);

    for (uint64_t i = 1; i <= 20; ++i) append(j, i);
    assert(tail.read(3, 20, 5, got, err) == JournalTail::Got::Ok && got.size() == 5);
    assert(got.front().logIndex == 3 && got.front().orderId == 3);
    assert(tail.read(18, 19, 100, got, err) == JournalTail::Got::Ok && got.size() == 2 &&
           "read past the durable index");

    assert(j.rewriteAtomically(image));
    for (uint64_t i = 21; i <= 25; ++i) append(j, i);
    // The replaced file is still open and still has its records; a record it
    // never had comes from the new one.
    assert(tail.read(20, 20, 1, got, err) == JournalTail::Got::Ok);
    assert(tail.read(21, 25, 100, got, err) == JournalTail::Got::Ok && got.size() == 5);
    assert(got.back().logIndex == 25 && got.back().orderId == 25);
    assert(tail.covered().index == 20 && tail.covered().term == 1);
    assert(tail.read(20, 25, 1, got, err) == JournalTail::Got::Behind);
    assert(tail.at(20, term, digest, err) == JournalTail::Got::Ok && term == 1 && digest == 0);
    assert(tail.at(25, term, digest, err) == JournalTail::Got::Ok && digest == j.lastDigest());
    assert(tail.at(19, term, digest, err) == JournalTail::Got::Behind);

    // A record the disk damaged is never handed out.
    tail.close();
    {
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(static_cast<std::streamoff>(sizeof(JournalFileHeader) + 7 * sizeof(JournalEntry) + 40));
        f.put('\x5a');
    }
    assert(tail.read(21, 25, 100, got, err) == JournalTail::Got::Ok && got.size() == 2);
    assert(tail.read(23, 25, 100, got, err) == JournalTail::Got::Unreadable);
    std::remove(path.c_str());
}

// One thread appends and checkpoints; another follows by index and must see
// every record once, whatever the file is at that moment. The follower holds
// each checkpoint until it has read what it drops, as the shipper does.
void tailFollowsAWriter() {
    const std::string path = freshPath("follow");
    constexpr uint64_t kRecords = 3000;
    Journal j(path);
    std::atomic<uint64_t> seen{0};
    j.setRewriteGate([&](uint64_t index) {
        while (seen.load() < index) std::this_thread::yield();
        return true;
    });
    std::thread follower([&] {
        JournalTail tail(path);
        std::vector<JournalEntry> got;
        std::string err;
        while (seen.load() < kRecords) {
            const uint64_t durable = j.durableIndex();
            if (durable == seen.load()) {
                std::this_thread::yield();
                continue;
            }
            tail.dropIfReplaced();
            const auto r = tail.read(seen.load() + 1, durable, 64, got, err);
            if (r != JournalTail::Got::Ok) {
                std::printf("at %llu: %s\n", (unsigned long long)seen.load(), err.c_str());
                assert(false && "a durable record could not be read");
            }
            for (const auto& e : got) assert(e.orderId == e.logIndex);
            seen.store(got.back().logIndex);
        }
    });
    for (uint64_t i = 1; i <= kRecords; ++i) {
        append(j, i);
        if (i % 500 == 0) {
            j.flush();
            assert(j.rewriteAtomically(image));
        }
    }
    j.flush();
    follower.join();
    assert(seen.load() == kRecords);
    std::remove(path.c_str());
}

void gateRefusesARewrite() {
    const std::string path = freshPath("gate");
    Journal j(path, Journal::SyncPolicy::Immediate);
    for (uint64_t i = 1; i <= 3; ++i) append(j, i);
    uint64_t asked = 0;
    j.setRewriteGate([&](uint64_t index) { asked = index; return false; });
    assert(!j.rewriteAtomically(image) && asked == 3);
    append(j, 4);
    assert(j.readAll(true, true).size() == 4 && "a refused rewrite changed the journal");
    j.setRewriteGate(nullptr);
    assert(j.rewriteAtomically(image));
    std::remove(path.c_str());
}

}  // namespace

int main() {
    keepsTheRecords();
    refusesWhatDoesNotContinue();
    durableIsNotAppended();
    tailReadsAcrossCheckpoints();
    tailFollowsAWriter();
    gateRefusesARewrite();
    std::puts("JournalReplicatedAppendTest passed");
    return 0;
}
