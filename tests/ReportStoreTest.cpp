// ReportStoreTest — the file behind the report streams (include/ReportStore.h):
// numbering per participant across reopen, nothing visible before its flush, a
// torn tail cut, and a damaged or foreign file refused rather than served.

#include "ReportStore.h"
#include "TempPath.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace OrderMatcher;

namespace {

#define CHECK(cond, what)                                                           \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, (what));   \
            std::abort();                                                           \
        }                                                                           \
    } while (0)

GatewayResponse report(OrderId id) {
    GatewayResponse r{};
    r.type = GatewayResponse::Type::OrderUpdateNotification;
    r.orderId = id;
    r.orderUpdate.orderId = id;
    r.orderUpdate.status = OrderStatus::Accepted;
    return r;
}

std::vector<OrderId> idsOf(const ReportStore& s, ParticipantId p, uint64_t from) {
    std::vector<OrderId> ids;
    s.read(p, from, 1000, [&](const GatewayResponse& r, const GatewayReportStream& st) {
        CHECK(st.participant == p && st.streamSeq == from + ids.size(), "stream tag");
        ids.push_back(r.orderId);
    });
    return ids;
}

void appendFile(const std::string& path, const std::string& bytes) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && ::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()),
          "append to the store file");
    ::close(fd);
}

// A report built in memory that held something else: every byte that is no
// field's is zero in the file, and every field is what it was.
void noStrayMemoryIsStored(const std::string& path) {
    alignas(GatewayResponse) unsigned char raw[sizeof(GatewayResponse)];
    std::memset(raw, 0xAA, sizeof raw);
    clearReportPadding(raw);
    constexpr size_t kTrade = offsetof(GatewayResponse, trade);
    constexpr size_t kUpdate = offsetof(GatewayResponse, orderUpdate);
    std::vector<bool> field(ReportStore::kResponseBytes, false);
    const auto mark = [&](size_t at, size_t size) { std::fill_n(field.begin() + long(at), size, true); };
#define FIELD(base, S, m) mark(base + offsetof(S, m), sizeof(S::m))
    FIELD(0, GatewayResponse, type);
    FIELD(0, GatewayResponse, orderId);
    FIELD(0, GatewayResponse, rejectReason);
    FIELD(0, GatewayResponse, sequenceId);
    FIELD(kTrade, Trade, tradeId);
    FIELD(kTrade, Trade, buyOrderId);
    FIELD(kTrade, Trade, sellOrderId);
    FIELD(kTrade, Trade, buyerId);
    FIELD(kTrade, Trade, sellerId);
    FIELD(kTrade, Trade, price);
    FIELD(kTrade, Trade, quantity);
    FIELD(kTrade, Trade, timestamp);
    FIELD(kTrade, Trade, sequenceNumber);
    FIELD(kTrade, Trade, symbolId);
    FIELD(kTrade, Trade, aggressorSide);
    FIELD(kTrade, Trade, auctionCross);
    FIELD(kUpdate, OrderUpdate, orderId);
    FIELD(kUpdate, OrderUpdate, status);
    FIELD(kUpdate, OrderUpdate, filledQty);
    FIELD(kUpdate, OrderUpdate, remainingQty);
    FIELD(kUpdate, OrderUpdate, lastFillPrice);
    FIELD(kUpdate, OrderUpdate, rejectReason);
    FIELD(kUpdate, OrderUpdate, timestamp);
    FIELD(kUpdate, OrderUpdate, sequenceNumber);
#undef FIELD
    for (size_t i = 0; i < field.size(); ++i)
        CHECK(raw[i] == (field[i] ? 0xAA : 0), "padding is cleared, and nothing else");

    GatewayResponse dirty = report(5);
    for (size_t i = 0; i < field.size(); ++i)
        if (!field[i]) reinterpret_cast<unsigned char*>(&dirty)[i] = 0xAA;
    ReportStore s;
    std::string err;
    CHECK(s.open(path, err), err.c_str());
    CHECK(s.append(7, dirty) == 1 && s.flush(), "stored");
    std::vector<unsigned char> rec(ReportStore::kRecordBytes);
    const int fd = ::open(path.c_str(), O_RDONLY);
    CHECK(fd >= 0 && ::pread(fd, rec.data(), rec.size(), ReportStore::kHeaderBytes) == ssize_t(rec.size()),
          "read the record back");
    ::close(fd);
    for (size_t i = 0; i < field.size(); ++i)
        CHECK(field[i] || rec[ReportStore::kPrefixBytes + i] == 0, "no stray memory in the file");
}

void numberingSurvivesReopen(const std::string& path) {
    {
        ReportStore s;
        std::string err;
        CHECK(s.open(path, err), err.c_str());
        CHECK(s.append(7, report(1)) == 1 && s.append(9, report(2)) == 1 &&
                  s.append(7, report(3)) == 2,
              "numbers are per participant, from 1");
        CHECK(s.last(7) == 0 && idsOf(s, 7, 1).empty(), "a report is visible before its flush");
        CHECK(s.flush() && s.last(7) == 2 && s.last(9) == 1, "flush");
        CHECK(s.append(7, report(4)) == 3 && s.flush(), "a second flush");
        CHECK(s.syncs() == 2 && s.reportsStored() == 4, "one sync per flush");
    }
    ReportStore s;
    std::string err;
    CHECK(s.open(path, err), err.c_str());
    CHECK(s.reportsStored() == 4 && s.last(7) == 3 && s.last(9) == 1, "reopen lost reports");
    CHECK((idsOf(s, 7, 2) == std::vector<OrderId>{3, 4}), "participant 7 from 2");
    CHECK((idsOf(s, 9, 1) == std::vector<OrderId>{2}), "participant 9");
    CHECK(s.append(9, report(5)) == 2 && s.flush(), "numbering carries on after reopen");
    std::puts("numberingSurvivesReopen passed");
}

void tornTailIsCut(const std::string& path) {
    const auto before = std::filesystem::file_size(path);
    appendFile(path, std::string(ReportStore::kRecordBytes / 2, '\x5a'));   // a write cut short
    ReportStore s;
    std::string err;
    CHECK(s.open(path, err), err.c_str());
    CHECK(std::filesystem::file_size(path) == before, "the torn tail was not cut");
    CHECK(s.last(9) == 2, "the records before the tail");
    std::puts("tornTailIsCut passed");
}

void damageInTheMiddleIsRefused(const std::string& path) {
    {
        const int fd = ::open(path.c_str(), O_WRONLY);
        const char junk = '\x01';
        CHECK(::pwrite(fd, &junk, 1, ReportStore::kHeaderBytes + 30) == 1, "damage record 0");
        ::close(fd);
    }
    ReportStore s;
    std::string err;
    CHECK(!s.open(path, err) && err.find("corrupt") != std::string::npos,
          "a damaged record with whole records after it was served");
    std::printf("  %s\n", err.c_str());
    std::puts("damageInTheMiddleIsRefused passed");
}

void foreignFileIsRefused() {
    const std::string path = uniqueTempPath("report_store_foreign");
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        const std::string other = "ob-report-store v1 record=8 response=4\n";
        CHECK(::write(fd, other.data(), other.size()) == static_cast<ssize_t>(other.size()), "w");
        ::close(fd);
    }
    ReportStore s;
    std::string err;
    CHECK(!s.open(path, err) && err.find("another report layout") != std::string::npos,
          "a store of another layout was opened");
    std::filesystem::remove(path);
    std::puts("foreignFileIsRefused passed");
}

// A mark is stored after every flush, so an index of them would grow as fast as
// the reports' own, and nobody reads one back. They are only counted, and the
// count carries on over a reopen.
void marksAreNotIndexed(const std::string& path) {
    const ParticipantId marks = ReportStore::kMarkParticipant;
    std::string err;
    for (uint64_t run = 0; run < 2; ++run) {
        ReportStore s;
        CHECK(s.open(path, err), err.c_str());
        CHECK(s.last(marks) == 2 * run, "marks counted over a reopen");
        CHECK(idsOf(s, marks, 1).empty(), "a scanned mark is indexed");
        CHECK(s.append(7, report(run + 1)) == run + 1 && s.beginFlush(10 * run + 1) &&
                  s.endFlush(s.syncBegun()) && s.mark(10 * run + 2), "a flush with a mark, and a mark");
        CHECK(s.last(marks) == 2 * run + 2 && s.markedThrough() == 10 * run + 2, "marks counted");
        CHECK(idsOf(s, marks, 1).empty(), "a flushed mark is indexed");
        CHECK(s.last(7) == run + 1 && idsOf(s, 7, 1).size() == run + 1, "reports still are");
    }
}

// Its file removed, or another put in its place, under an open store: nothing is
// said to be stored from then on, since the next start would not find it.
void aFileGoneFailsTheStore(const std::string& path) {
    const std::string aside = path + ".aside";
    for (const bool replaced : {false, true}) {
        std::string err;
        {
            ReportStore s;
            CHECK(s.open(path, err), err.c_str());
            CHECK(s.append(7, report(1)) == 1 && s.flush(), "stored under its name");
            std::filesystem::rename(path, aside);
            if (replaced) ::close(::open(path.c_str(), O_WRONLY | O_CREAT, 0644));
            CHECK(s.append(7, report(2)) == 2, "buffered");
            CHECK(!s.flush() && s.failed(), "a report was stored where no restart finds it");
            CHECK(s.last(7) == 1 && s.append(7, report(3)) == 0, "and it takes no more");
        }
        std::filesystem::rename(aside, path);
        ReportStore s;
        CHECK(s.open(path, err), err.c_str());
        CHECK((idsOf(s, 7, 1) == std::vector<OrderId>{1}), "put back, it has what was stored");
        std::filesystem::remove(path);
    }
}

}  // namespace

int main() {
    const std::string path = uniqueTempPath("report_store");
    std::filesystem::remove(path);
    numberingSurvivesReopen(path);
    tornTailIsCut(path);
    damageInTheMiddleIsRefused(path);
    std::filesystem::remove(path);
    noStrayMemoryIsStored(path);
    std::filesystem::remove(path);
    marksAreNotIndexed(path);
    std::filesystem::remove(path);
    aFileGoneFailsTheStore(path);
    foreignFileIsRefused();
    std::puts("ReportStoreTest passed");
    return 0;
}
