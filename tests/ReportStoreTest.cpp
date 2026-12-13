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

}  // namespace

int main() {
    const std::string path = uniqueTempPath("report_store");
    std::filesystem::remove(path);
    numberingSurvivesReopen(path);
    tornTailIsCut(path);
    damageInTheMiddleIsRefused(path);
    std::filesystem::remove(path);
    foreignFileIsRefused();
    std::puts("ReportStoreTest passed");
    return 0;
}
