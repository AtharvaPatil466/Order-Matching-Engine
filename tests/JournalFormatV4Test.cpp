// JournalFormatV4Test — what is on disk in journal format v4, what happens to a
// v3 file, and what replay refuses.
//
// The v3 file is tests/fixtures/journal_v3.wal, written by the last build that
// wrote v3 (make_journal_v3.cpp beside it says how): a checkpoint of two books
// and four records after it, 14 records in all.

#include "Journal.h"
#include "JournalV3File.h"
#include "MatchingEngine.h"
#include "TempPath.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

using namespace OrderMatcher;
namespace fs = std::filesystem;

namespace {

std::vector<char> bytesOf(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void writeBytes(const std::string& path, const std::vector<char>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    assert(out.good());
}

// The version and record size where every build since the header looks.
uint32_t u32At(const std::vector<char>& bytes, size_t at) {
    uint32_t v = 0;
    assert(bytes.size() >= at + 4);
    std::memcpy(&v, bytes.data() + at, 4);
    return v;
}

std::string freshPath(const char* name) {
    const std::string path = uniqueTempPath(std::string("journal_v4_") + name + ".wal");
    std::remove(path.c_str());
    return path;
}

std::string v3Copy(const char* name) {
    const std::string path = freshPath(name);
    fs::copy_file(OB_JOURNAL_V3_FIXTURE, path);
    assert(u32At(bytesOf(path), 8) == 3 && "the fixture is not a v3 file");
    return path;
}

void append(Journal& j, uint64_t id) {
    j.logAddOrder(id, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
}

// ── New files ───────────────────────────────────────────────────────────────

void newFileIsV4() {
    const std::string path = freshPath("new");
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        assert(j.formatVersion() == 4 && j.term() == 1);
        for (uint64_t i = 1; i <= 3; ++i) append(j, i);
        assert(j.setTerm(4));
        append(j, 4);
        assert(!j.setTerm(3) && j.term() == 4 && "a term may not fall");
        assert(!j.setTerm(0));
    }
    const auto bytes = bytesOf(path);
    // What a v3 build reads first, and refuses the file by: either is enough.
    assert(u32At(bytes, 8) == 4 && u32At(bytes, 12) == 150);
    assert(bytes.size() == 48 + 4 * 150);

    Journal j(path);
    const auto entries = j.readAll(true, true);
    assert(entries.size() == 4);
    for (size_t i = 0; i < 4; ++i) {
        assert(entries[i].logIndex == i + 1);
        assert(entries[i].term == (i < 3 ? 1u : 4u));
    }
    assert(j.term() == 4 && "a reopened journal went back to a lower term");
    std::remove(path.c_str());
}

// The term and the index are inside the CRC: a flipped bit in either is damage.
void termAndIndexAreCovered() {
    const std::string path = freshPath("crc");
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        append(j, 1);
    }
    const auto good = bytesOf(path);
    for (size_t at = 48 + offsetof(JournalEntry, term); at < 48 + offsetof(JournalEntry, checksum); ++at) {
        auto bad = good;
        bad.at(at) = static_cast<char>(bad.at(at) ^ 1);
        writeBytes(path, bad);
        assert(Journal(path).recoveryFailed());
    }
    // And every byte of the header: it says where the log continues from.
    for (size_t at = 0; at < 44; ++at) {
        auto bad = good;
        bad.at(at) = static_cast<char>(bad.at(at) ^ 0x40);
        writeBytes(path, bad);
        Journal j(path);
        assert(j.recoveryFailed() && j.readAll(true, true).empty());
    }
    std::remove(path.c_str());
}

// A crash inside the first write leaves less than a header: nothing was in it.
void tornHeaderIsCut() {
    const std::string path = freshPath("torn");
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        append(j, 1);
    }
    const auto whole = bytesOf(path);
    for (size_t keep : {size_t{5}, size_t{24}, size_t{30}, size_t{47}, size_t{48}, size_t{60}}) {
        writeBytes(path, {whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(keep)});
        {
            Journal j(path, Journal::SyncPolicy::Immediate);
            assert(!j.recoveryFailed() && j.lastIndex() == 0);
            append(j, 9);
        }
        Journal j(path);
        const auto entries = j.readAll(true, true);
        assert(j.formatVersion() == 4 && entries.size() == 1);
        assert(entries[0].orderId == 9 && entries[0].logIndex == 1 && entries[0].term == 1);
    }
    std::remove(path.c_str());
    std::remove((path + ".torn").c_str());
}

// ── A v3 file ───────────────────────────────────────────────────────────────

void expectFixtureBook(MatchingEngine& e) {
    const Order* one = e.getOrderBook(1)->getOrder(1);
    assert(one && one->price == 9999 && one->remainingQty == 40 && one->cumQty == 60);
    assert(!e.getOrderBook(1)->getOrder(3) && "a cancelled order came back");
    assert(e.getOrderBook(1)->getOrder(4) && e.getOrderBook(2)->getOrder(1) &&
           e.getOrderBook(2)->getOrder(5));
}

void v3FileBootsAndStaysV3UntilACheckpoint() {
    const std::string path = v3Copy("boot");
    const auto original = bytesOf(path);
    {
        Journal j(path);
        assert(!j.recoveryFailed() && j.formatVersion() == 3);
        const auto entries = j.readAll(true, true);
        assert(entries.size() == 14 && j.lastIndex() == 14);
        for (size_t i = 0; i < entries.size(); ++i) {
            assert(entries[i].term == 0 && entries[i].logIndex == i + 1);
            assert(entries[i].checksum ==
                   computeCRC32(&entries[i], offsetof(JournalEntry, checksum)));
        }
    }
    assert(bytesOf(path) == original && "reading a v3 file changed it");

    uint64_t last = 0;
    {
        MatchingEngine e;
        e.addSymbol(1);
        e.addSymbol(2);
        assert(e.enableJournal(path, Journal::SyncPolicy::Immediate));
        e.replayJournal();
        assert(e.replayRefusals() == 0 && e.restoreRefusals() == 0);
        expectFixtureBook(e);
        e.start();
        e.submitOrder(1, 6, 106, Side::Buy, 9980, 5, OrderType::Limit);
        last = e.getJournal()->lastIndex();
        assert(last > 14 && e.getJournal()->formatVersion() == 3);
        e.stop();
    }
    // Appended to, it is a v3 file still: the same bytes, then whole records of
    // v3's length, each with v3's CRC. A v3 build can go on with it.
    auto bytes = bytesOf(path);
    assert(u32At(bytes, 8) == 3 && u32At(bytes, 12) == kV3Record);
    assert(bytes.size() == kV3Header + last * kV3Record);
    assert(std::equal(original.begin(), original.end(), bytes.begin()));
    for (size_t i = 0; i < last; ++i) {
        const char* rec = bytes.data() + kV3Header + i * kV3Record;
        uint64_t sequence = 0;
        std::memcpy(&sequence, rec + 1, 8);
        assert(sequence == i + 1);
        uint32_t crc = 0;
        std::memcpy(&crc, rec + kV3Record - 4, 4);
        assert(crc == computeCRC32(rec, kV3Record - 4));
    }

    uint64_t afterCheckpoint = 0;
    {   // The checkpoint rewrites it as v4, and the index goes on.
        MatchingEngine e;
        e.addSymbol(1);
        e.addSymbol(2);
        assert(e.enableJournal(path, Journal::SyncPolicy::Immediate));
        e.replayJournal();
        e.start();
        last = e.getJournal()->lastIndex();
        e.checkpoint();
        assert(e.getJournal()->formatVersion() == 4);
        assert(e.getJournal()->lastIndex() == last && "the checkpoint renumbered the log");
        e.submitOrder(1, 7, 107, Side::Buy, 9970, 5, OrderType::Limit);
        afterCheckpoint = e.getJournal()->lastIndex();
        assert(afterCheckpoint > last);
        e.stop();
    }
    assert(u32At(bytesOf(path), 8) == 4);
    {
        MatchingEngine e;
        e.addSymbol(1);
        e.addSymbol(2);
        assert(e.enableJournal(path));
        e.replayJournal();
        expectFixtureBook(e);
        assert(e.getOrderBook(1)->getOrder(6) && e.getOrderBook(1)->getOrder(7));
        assert(e.getJournal()->lastIndex() == afterCheckpoint);
        for (const auto& r : e.getJournal()->readAll(true, true))
            assert(r.logIndex == 0 ? r.term == 0 : r.logIndex > last && r.term == 1);
    }
    std::remove(path.c_str());
}

// Records appended to the v3 file while the checkpoint was being built go to
// the v4 file with the index they had, at term 0; later ones have the node's.
void v3TailIsCarriedIntoV4() {
    const std::string path = v3Copy("tail");
    {
        Journal j(path, Journal::SyncPolicy::GroupCommit, 4);
        assert(j.setTerm(2));
        assert(j.prepareRewrite([](Journal& snap) {
            snap.logSnapshot(1, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
        }, j.lastPosition()));
        for (uint64_t i = 15; i <= 20; ++i) append(j, i);
        assert(j.commitRewrite(6));
        assert(j.lastIndex() == 20);
        append(j, 21);
    }
    Journal j(path);
    const auto entries = j.readAll(true, true);
    assert(!j.recoveryFailed() && entries.size() == 8);
    assert(entries[0].entryType == JournalEntry::Type::Snapshot && entries[0].logIndex == 0);
    for (uint64_t i = 1; i < 8; ++i) {
        assert(entries[i].orderId == 14 + i && entries[i].logIndex == 14 + i);
        assert(entries[i].term == (i < 7 ? 0u : 2u));
    }
    std::remove(path.c_str());
}

void tornV3TailIsCutAtV3Length() {
    const std::string path = v3Copy("v3torn");
    auto bytes = bytesOf(path);
    bytes.insert(bytes.end(), kV3Record - 1, '\x01');   // one byte short of a record
    writeBytes(path, bytes);
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        assert(!j.recoveryFailed() && j.lastIndex() == 14);
        append(j, 15);
    }
    assert(bytesOf(path).size() == kV3Header + 15 * kV3Record);
    bytes.push_back('\x01');   // a whole record's worth: refused, as in v4
    writeBytes(path, bytes);
    assert(Journal(path).recoveryFailed());
    std::remove(path.c_str());
    std::remove((path + ".torn").c_str());
}

// ── What replay refuses ─────────────────────────────────────────────────────

// A checkpoint covering 1..5, then records 6..9 in term 2. `edit` forges the
// file's records; each is sealed again, so only the order is wrong.
void expectRefused(const char* what, size_t usable,
                   const std::function<void(std::vector<JournalEntry>&)>& edit) {
    const std::string path = freshPath("order");
    {
        Journal j(path, Journal::SyncPolicy::Immediate);
        for (uint64_t i = 1; i <= 5; ++i) append(j, i);
        assert(j.rewriteAtomically([](Journal& snap) {
            for (OrderId id = 1; id <= 2; ++id)
                snap.logSnapshot(id, 7, 1, Side::Buy, 10000, 10, OrderType::Limit);
        }));
        assert(j.setTerm(2));
        for (uint64_t i = 6; i <= 9; ++i) append(j, i);
    }
    std::vector<JournalEntry> entries = Journal(path).readAll(true, true);
    assert(entries.size() == 6 && "the unforged file must read whole");
    edit(entries);
    auto bytes = bytesOf(path);
    bytes.resize(sizeof(JournalFileHeader));
    for (auto& e : entries) {
        e.checksum = computeCRC32(&e, offsetof(JournalEntry, checksum));
        const char* raw = reinterpret_cast<const char*>(&e);
        bytes.insert(bytes.end(), raw, raw + sizeof e);
    }
    writeBytes(path, bytes);
    {
        Journal j(path);
        assert(j.readAll(true, false).size() == entries.size() && "every record is intact");
        const size_t got = j.readAll(true, true).size();
        if (got != usable || !j.recoveryFailed())
            std::printf("  %s: strict read %zu, expected %zu, refused %d\n", what, got, usable,
                        j.recoveryFailed());
        assert(got == usable && j.recoveryFailed());
        append(j, 99);
        j.flush();
    }
    assert(bytesOf(path) == bytes && "a refused journal was written to");
    MatchingEngine e;
    e.addSymbol(1);
    assert(!e.enableJournal(path) && "the boot must stop on it");
    std::remove(path.c_str());
}

void replayRefusesABrokenOrder() {
    expectRefused("gap in the index", 3, [](auto& e) {
        for (size_t i = 3; i < e.size(); ++i) ++e[i].logIndex;
    });
    expectRefused("gap after the checkpoint", 2, [](auto& e) {
        for (size_t i = 2; i < e.size(); ++i) ++e[i].logIndex;
    });
    expectRefused("repeated index", 4, [](auto& e) { e[4].logIndex = e[3].logIndex; });
    expectRefused("index the checkpoint covers", 2, [](auto& e) {
        for (size_t i = 2; i < e.size(); ++i) --e[i].logIndex;
    });
    expectRefused("term that falls", 5, [](auto& e) { e[5].term = 1; });
    expectRefused("term below the checkpoint's", 2, [](auto& e) { e[2].term = 0; });
    expectRefused("checkpoint record inside the log", 4, [](auto& e) {
        e[4].logIndex = 0;
        e[4].term = 0;
    });
    expectRefused("position gap", 1, [](auto& e) {
        for (size_t i = 1; i < e.size(); ++i) ++e[i].sequenceNumber;
    });
    // Of a file with nothing usable, too.
    expectRefused("first record", 0, [](auto& e) { e[0].term = 7; });
}

}  // namespace

int main() {
    newFileIsV4();
    termAndIndexAreCovered();
    tornHeaderIsCut();
    v3FileBootsAndStaysV3UntilACheckpoint();
    v3TailIsCarriedIntoV4();
    tornV3TailIsCutAtV3Length();
    replayRefusesABrokenOrder();
    std::puts("JournalFormatV4Test passed");
    return 0;
}
