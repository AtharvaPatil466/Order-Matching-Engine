// MoldStoreTest — the file-backed packet journal (MoldPacketJournal with a
// store) and the venue feed's retransmitStoreFile.
//
// Coverage:
//   1. With a store, every recorded message is answered byte for byte however
//      far behind the in-memory capacity it is; memory holds no per-message
//      entry.
//   2. The store survives a restart: a second journal (and a second feed) on
//      the same file serves what the first sent. Another session's file, a
//      corrupt record before the tail, and a store holding numbers the feed
//      would send again refuse to open; a torn tail is cut and the store opens.
//   3. A crash leaves a hole (the seq file's lease skips unsent numbers): a
//      re-request is answered with the run up to the hole, or after a hole
//      with the run that ends the range and End of Session, never with a
//      stall or with bytes under the wrong number.
//   4. A store that cannot be written stops appending, cut back to its last
//      whole record; the feed keeps publishing and the unwritten numbers are
//      answered as unavailable.
//   5. The cost of record() on the publishing thread, in memory and with the
//      store (printed, not gated).

#include "ItchProtocol.h"
#include "ItchRetransmissionService.h"
#include "ItchVenueFeed.h"
#include "MoldPacketJournal.h"
#include "MoldUDP64.h"
#include "SoupBinTCP.h"
#include "TempPath.h"
#include "WireBytes.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace OrderMatcher;

static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name)                                                        \
    std::cout << "  " << #name << "... " << std::flush;                   \
    try
#define END                                                               \
    catch (const std::exception& e) {                                     \
        std::cout << "FAIL: " << e.what() << "\n";                        \
        ++tests_failed;                                                   \
        return;                                                           \
    }                                                                     \
    std::cout << "ok\n";                                                  \
    ++tests_passed;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            throw std::runtime_error("CHECK failed: " #cond);             \
        }                                                                 \
    } while (0)

namespace {

// Where a feed whose datagrams nobody reads sends them: this lane's port range.
constexpr uint16_t kNoListenerPort = 32400;
constexpr size_t   kHeaderBytes = 64;   // the store's file header
constexpr size_t   kRecordBytes = 64;   // one stored message

// A message of 12..50 bytes whose content names its sequence number.
std::string messageFor(uint64_t seq) {
    std::string m(12 + seq % 39, '\0');
    for (size_t i = 0; i < m.size(); ++i) m[i] = static_cast<char>((seq * 31 + i * 7) & 0xFF);
    return m;
}

void recordAll(MoldPacketJournal& j, uint64_t from, uint64_t to) {
    for (uint64_t seq = from; seq <= to; ++seq) {
        const std::string m = messageFor(seq);
        j.record(seq, m.data(), static_cast<uint16_t>(m.size()));
    }
}

// What replayRange delivered, in order.
struct Replay {
    std::vector<uint64_t> seqs;
    bool exact = true;   // every message equal to messageFor(its seq)
};

Replay replay(const MoldPacketJournal& j, uint64_t start, uint16_t count) {
    Replay r;
    const size_t n = j.replayRange(start, count, [&](uint64_t seq, const uint8_t* d, size_t len) {
        r.seqs.push_back(seq);
        if (std::string(reinterpret_cast<const char*>(d), len) != messageFor(seq)) r.exact = false;
    });
    if (n != r.seqs.size()) r.exact = false;
    return r;
}

std::vector<uint64_t> range(uint64_t from, uint64_t to) {
    std::vector<uint64_t> v;
    for (uint64_t s = from; s <= to; ++s) v.push_back(s);
    return v;
}

off_t fileSize(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
}

void overwrite(const std::string& path, off_t at, const std::string& bytes) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(at);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    CHECK(f.good());
}

void append(const std::string& path, const std::string& bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::app);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    CHECK(f.good());
}

std::string freshPath(const std::string& name) {
    const std::string p = uniqueTempPath(name);
    std::remove(p.c_str());
    return p;
}

// A SoupBinTCP client of the re-request service: blocking, 2 s timeout.
struct SoupClient {
    int fd = -1;
    explicit SoupClient(uint16_t port) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        timeval tv{2, 0};
        if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0) {
            if (fd >= 0) ::close(fd);
            fd = -1;
            return;
        }
        uint8_t login[3 + SOUP_SIZE_LOGIN_REQUEST_PAYLOAD];
        soupWriteLoginRequest(login, "SUB", "PASS", "", 0);
        if (!send(login, sizeof login) || recvPacket().at(0) != SOUP_PT_LOGIN_ACCEPTED) {
            ::close(fd);
            fd = -1;
        }
    }
    ~SoupClient() { if (fd >= 0) ::close(fd); }
    bool send(const uint8_t* p, size_t n) { return ::send(fd, p, n, 0) == static_cast<ssize_t>(n); }
    bool request(uint64_t start, uint16_t count) {
        uint8_t inner[ITCH_RETRANSMIT_REQUEST_BYTES];
        buildRetransmitRequest(inner, start, count);
        uint8_t req[3 + ITCH_RETRANSMIT_REQUEST_BYTES];
        soupWriteEnvelope(req, SOUP_PT_UNSEQUENCED_DATA, inner, sizeof inner);
        return send(req, sizeof req);
    }
    bool recvExactly(uint8_t* p, size_t n) {
        for (size_t got = 0; got < n;) {
            const ssize_t r = ::recv(fd, p + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    }
    // One SoupBinTCP packet: type byte then payload; empty on timeout/close.
    std::vector<uint8_t> recvPacket() {
        uint8_t len[2];
        if (!recvExactly(len, 2)) return {};
        std::vector<uint8_t> body(readU16BE(len));
        if (body.empty() || !recvExactly(body.data(), body.size())) return {};
        return body;
    }
    // The next `n` packets must be Sequenced Data carrying `want`, in order.
    bool expectMessages(const std::vector<std::string>& want) {
        for (const std::string& m : want) {
            const std::vector<uint8_t> p = recvPacket();
            if (p.empty() || p[0] != SOUP_PT_SEQUENCED_DATA ||
                std::string(p.begin() + 1, p.end()) != m) {
                return false;
            }
        }
        return true;
    }
    bool expectEndOfSession() {
        const std::vector<uint8_t> p = recvPacket();
        return !p.empty() && p[0] == SOUP_PT_END_OF_SESSION;
    }
};

// Every ITCH message the feed put on the wire, by sequence number.
struct WireCapture {
    int fd = -1;
    uint16_t port = 0;
    WireCapture() {
        fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof a;
        if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 ||
            ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            return;
        }
        port = ntohs(a.sin_port);
        timeval tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        int buf = 4 << 20;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof buf);
    }
    ~WireCapture() { if (fd >= 0) ::close(fd); }
    // Reads until `n` messages have arrived; each datagram may carry several.
    std::map<uint64_t, std::string> take(size_t n) {
        std::map<uint64_t, std::string> out;
        MoldUDP64Subscriber sub;
        sub.setOnMessage([&](uint64_t seq, const uint8_t* d, size_t len) {
            out.emplace(seq, std::string(reinterpret_cast<const char*>(d), len));
        });
        std::vector<uint8_t> buf(64 * 1024);
        while (out.size() < n) {
            const ssize_t r = ::recv(fd, buf.data(), buf.size(), 0);
            if (r <= 0) break;
            sub.feedPacket(buf.data(), static_cast<size_t>(r));
        }
        return out;
    }
};

ItchVenueFeedConfig storeConfig(const std::string& name, uint16_t destPort) {
    ItchVenueFeedConfig cfg;
    cfg.session = "VENUE";
    cfg.destIp = "127.0.0.1";
    cfg.destPort = destPort;
    cfg.seqFile = freshPath(name + "_seq");
    cfg.seqReserveBlock = 1024;
    cfg.retransmitStoreFile = freshPath(name + "_store");
    cfg.retransmitCapacity = 16;   // far below what the tests re-request
    cfg.retransmit = true;         // loopback, ephemeral port
    return cfg;
}

std::vector<std::string> messagesIn(const std::map<uint64_t, std::string>& wire,
                                     uint64_t from, uint64_t to) {
    std::vector<std::string> v;
    for (uint64_t s = from; s <= to; ++s) v.push_back(wire.at(s));
    return v;
}

}  // namespace

void test_StoreServesBeyondMemoryCapacity() {
    TEST(StoreServesBeyondMemoryCapacity) {
        const std::string path = freshPath("mold_store_capacity");
        MoldPacketJournal j(16);
        std::string err;
        CHECK(j.openStore(path, "VENUE", 1, err));
        recordAll(j, 1, 1000);
        CHECK(j.size() == 1000);
        CHECK(j.lowestSeq() == 1 && j.highestSeq() == 1000);
        CHECK(j.contains(1) && j.contains(1000) && !j.contains(1001));
        const Replay oldest = replay(j, 1, 10);
        CHECK(oldest.seqs == range(1, 10) && oldest.exact);
        const Replay toEnd = replay(j, 990, 0);
        CHECK(toEnd.seqs == range(990, 1000) && toEnd.exact);
        const Replay above = replay(j, 1001, 5);
        CHECK(above.seqs.empty());
        CHECK(fileSize(path) == static_cast<off_t>(kHeaderBytes + 1000 * kRecordBytes));
        j.closeStore();

        MoldPacketJournal memory(16);   // without a store: the last 16 only
        recordAll(memory, 1, 1000);
        CHECK(memory.lowestSeq() == 985 && replay(memory, 1, 10).seqs.empty());
        std::remove(path.c_str());
    } END
}

void test_StoreSurvivesReopen() {
    TEST(StoreSurvivesReopen) {
        const std::string path = freshPath("mold_store_reopen");
        std::string err;
        {
            MoldPacketJournal j(16);
            CHECK(j.openStore(path, "VENUE", 1, err));
            recordAll(j, 1, 100);
        }   // closed by the destructor, as a process exit would
        MoldPacketJournal j(16);
        CHECK(j.openStore(path, "VENUE", 101, err));
        CHECK(j.size() == 100 && j.lowestSeq() == 1 && j.highestSeq() == 100);
        const Replay all = replay(j, 1, 100);
        CHECK(all.seqs == range(1, 100) && all.exact);
        recordAll(j, 101, 120);                    // continues the same run
        const Replay across = replay(j, 90, 31);
        CHECK(across.seqs == range(90, 120) && across.exact);
        CHECK(j.lowestSeq() == 1);
        std::remove(path.c_str());
    } END
}

void test_StoreRefusesWhatItCannotServe() {
    TEST(StoreRefusesWhatItCannotServe) {
        const std::string path = freshPath("mold_store_refuse");
        std::string err;
        {
            MoldPacketJournal j(16);
            CHECK(j.openStore(path, "VENUE", 1, err));
            recordAll(j, 1, 50);
        }
        MoldPacketJournal other(16);               // another session's file
        CHECK(!other.openStore(path, "OTHER", 51, err));
        CHECK(err.find(path) != std::string::npos && err.find("VENUE") != std::string::npos &&
              err.find("remove") != std::string::npos);

        MoldPacketJournal reuse(16);               // the feed would resend 40..50
        CHECK(!reuse.openStore(path, "VENUE", 40, err));
        CHECK(err.find(path) != std::string::npos && err.find("50") != std::string::npos);

        // One byte of record 10's payload flipped: corrupt before the tail.
        const off_t at = static_cast<off_t>(kHeaderBytes + 9 * kRecordBytes + 20);
        std::ifstream in(path, std::ios::binary);
        in.seekg(at);
        char c = 0;
        in.get(c);
        in.close();
        overwrite(path, at, std::string(1, static_cast<char>(c ^ 0x01)));
        MoldPacketJournal corrupt(16);
        CHECK(!corrupt.openStore(path, "VENUE", 51, err));
        CHECK(err.find(path) != std::string::npos && err.find("corrupt") != std::string::npos);

        overwrite(path, 0, "not a store");
        MoldPacketJournal notStore(16);
        CHECK(!notStore.openStore(path, "VENUE", 51, err));
        CHECK(err.find(path) != std::string::npos);
        std::remove(path.c_str());
    } END
}

void test_StoreCutsTornTail() {
    TEST(StoreCutsTornTail) {
        const std::string path = freshPath("mold_store_torn");
        const off_t whole = static_cast<off_t>(kHeaderBytes + 50 * kRecordBytes);
        std::string err;
        {
            MoldPacketJournal j(16);
            CHECK(j.openStore(path, "VENUE", 1, err));
            recordAll(j, 1, 50);
        }
        append(path, std::string(30, '\x5a'));      // a partial record
        {
            MoldPacketJournal j(16);
            CHECK(j.openStore(path, "VENUE", 51, err));
            CHECK(fileSize(path) == whole && j.highestSeq() == 50);
            recordAll(j, 51, 51);
            CHECK(replay(j, 49, 3).seqs == range(49, 51));
        }
        // A whole last record of garbage (a crash that extended the file
        // before its bytes landed) is the tail too.
        append(path, std::string(kRecordBytes, '\0'));
        append(path, std::string(kRecordBytes, '\x11'));
        MoldPacketJournal j(16);
        CHECK(j.openStore(path, "VENUE", 52, err));
        CHECK(fileSize(path) == whole + static_cast<off_t>(kRecordBytes) && j.highestSeq() == 51);
        const Replay all = replay(j, 1, 51);
        CHECK(all.seqs == range(1, 51) && all.exact);
        std::remove(path.c_str());
    } END
}

// After a crash the feed resumes past its whole reservation: 101..1024 were
// never sent. The store holds 1..100 and 1025.. and must say so.
void test_HoleAfterCrashIsUnavailableNotPending() {
    TEST(HoleAfterCrashIsUnavailableNotPending) {
        const std::string path = freshPath("mold_store_hole");
        std::string err;
        {
            MoldPacketJournal j(16);
            CHECK(j.openStore(path, "VENUE", 1, err));
            recordAll(j, 1, 100);
        }
        MoldPacketJournal j(16);
        CHECK(j.openStore(path, "VENUE", 1025, err));
        recordAll(j, 1025, 1034);
        CHECK(j.size() == 110 && j.highestSeq() == 1034);
        CHECK(j.contains(100) && !j.contains(101) && !j.contains(1024) && j.contains(1025));
        // Up to the hole: a prefix, so the service leaves the connection open.
        const Replay upTo = replay(j, 95, 20);
        CHECK(upTo.seqs == range(95, 100) && upTo.exact);
        // From inside the hole: the run that ends the range, so the service
        // answers it and then End of Session (first delivered > start).
        const Replay past = replay(j, 101, 930);
        CHECK(past.seqs == range(1025, 1030) && past.exact);
        // Wholly inside the hole: nothing, and below lowestSeq(), so the
        // service answers End of Session rather than waiting for it.
        CHECK(replay(j, 200, 100).seqs.empty());
        CHECK(j.lowestSeq() == 1025);
        // And it all survives another reopen.
        j.closeStore();
        MoldPacketJournal again(16);
        CHECK(again.openStore(path, "VENUE", 1035, err));
        CHECK(again.size() == 110 && again.lowestSeq() == 1025 && !again.contains(500));
        CHECK(replay(again, 101, 930).seqs == range(1025, 1030));
        std::remove(path.c_str());
    } END
}

// The file size limit makes write(2) fail the way a full disk does: the
// record that crosses it is written in part, every later one not at all.
void test_UnwritableStoreAnswersUnavailable() {
    TEST(UnwritableStoreAnswersUnavailable) {
        const std::string path = freshPath("mold_store_full");
        std::string err;
        MoldPacketJournal j(16);
        CHECK(j.openStore(path, "VENUE", 1, err));
        std::signal(SIGXFSZ, SIG_IGN);
        rlimit old{};
        CHECK(::getrlimit(RLIMIT_FSIZE, &old) == 0);
        rlimit cap = old;
        cap.rlim_cur = kHeaderBytes + 10 * kRecordBytes + 30;
        CHECK(::setrlimit(RLIMIT_FSIZE, &cap) == 0);
        recordAll(j, 1, 20);                       // 11 is cut short, 12..20 fail
        CHECK(::setrlimit(RLIMIT_FSIZE, &old) == 0);
        std::signal(SIGXFSZ, SIG_DFL);

        CHECK(j.storeFailed());
        CHECK(fileSize(path) == static_cast<off_t>(kHeaderBytes + 10 * kRecordBytes));
        recordAll(j, 21, 25);                      // the disk is back: still not appended
        CHECK(fileSize(path) == static_cast<off_t>(kHeaderBytes + 10 * kRecordBytes));
        CHECK(j.size() == 10 && j.highestSeq() == 25);
        CHECK(replay(j, 1, 10).seqs == range(1, 10));
        CHECK(replay(j, 12, 5).seqs.empty());
        CHECK(j.lowestSeq() > 12);                 // so the service answers 'Z'
        j.closeStore();
        MoldPacketJournal reopened(16);            // a whole file: no corruption
        CHECK(reopened.openStore(path, "VENUE", 26, err));
        CHECK(reopened.highestSeq() == 10 && !reopened.storeFailed());
        std::remove(path.c_str());
    } END
}

void test_FeedRestartServesPreRestartRange() {
    TEST(FeedRestartServesPreRestartRange) {
        WireCapture wire;
        CHECK(wire.port != 0);
        const ItchVenueFeedConfig cfg = storeConfig("feed_store_restart", wire.port);
        std::string err;
        {
            ItchVenueFeed a(cfg);
            CHECK(a.start(err));
            for (int i = 0; i < 100; ++i) a.publishSystemEvent(ITCH_SE_START_OF_MARKET);
            a.stop();
        }
        const std::map<uint64_t, std::string> sent = wire.take(100);
        CHECK(sent.size() == 100);
        ItchVenueFeed b(cfg);
        CHECK(b.start(err));
        CHECK(b.nextSequence() == 101);
        SoupClient soup(b.retransmitPort());
        CHECK(soup.fd >= 0);
        CHECK(soup.request(1, 100));
        CHECK(soup.expectMessages(messagesIn(sent, 1, 100)));
        b.stop();
        std::remove(cfg.seqFile.c_str());
        std::remove(cfg.retransmitStoreFile.c_str());
    } END
}

void test_FeedCrashHoleAnsweredWithEndOfSession() {
    TEST(FeedCrashHoleAnsweredWithEndOfSession) {
        WireCapture wire;
        CHECK(wire.port != 0);
        const ItchVenueFeedConfig cfg = storeConfig("feed_store_crash", wire.port);
        const std::string crashed = cfg.seqFile + ".crashed";
        std::string err;
        {
            ItchVenueFeed a(cfg);
            CHECK(a.start(err));
            for (int i = 0; i < 100; ++i) a.publishSystemEvent(ITCH_SE_START_OF_MARKET);
            std::ifstream in(cfg.seqFile, std::ios::binary);   // what a crash leaves
            std::ofstream(crashed, std::ios::binary | std::ios::trunc) << in.rdbuf();
            a.stop();
        }
        ItchVenueFeedConfig afterCrash = cfg;
        afterCrash.seqFile = crashed;
        ItchVenueFeed b(afterCrash);
        CHECK(b.start(err));
        CHECK(b.nextSequence() == 1025);           // 101..1024 were never sent
        for (int i = 0; i < 10; ++i) b.publishSystemEvent(ITCH_SE_START_OF_MARKET);
        const std::map<uint64_t, std::string> sent = wire.take(110);
        CHECK(sent.size() == 110 && sent.count(1025) && !sent.count(101));

        {   // Held before the hole, then the run up to it; the connection stays
            // open, so a second request on it is answered.
            SoupClient soup(b.retransmitPort());
            CHECK(soup.fd >= 0);
            CHECK(soup.request(1, 100));
            CHECK(soup.expectMessages(messagesIn(sent, 1, 100)));
            CHECK(soup.request(95, 20));
            CHECK(soup.expectMessages(messagesIn(sent, 95, 100)));
            CHECK(soup.request(1025, 1));
            CHECK(soup.expectMessages(messagesIn(sent, 1025, 1025)));
        }
        {   // From inside the hole: the numbers after it, then End of Session.
            SoupClient soup(b.retransmitPort());
            CHECK(soup.request(101, 930));
            CHECK(soup.expectMessages(messagesIn(sent, 1025, 1030)));
            CHECK(soup.expectEndOfSession());
        }
        {   // Wholly inside the hole: End of Session at once, not silence.
            SoupClient soup(b.retransmitPort());
            CHECK(soup.request(200, 100));
            CHECK(soup.expectEndOfSession());
        }
        b.stop();
        std::remove(cfg.seqFile.c_str());
        std::remove(crashed.c_str());
        std::remove(cfg.retransmitStoreFile.c_str());
    } END
}

void test_FeedRefusesStoreItCannotUse() {
    TEST(FeedRefusesStoreItCannotUse) {
        ItchVenueFeedConfig cfg = storeConfig("feed_store_refuse", kNoListenerPort);
        cfg.retransmit = false;
        std::string err;
        {
            ItchVenueFeedConfig noSeq = cfg;       // a restart would reuse numbers
            noSeq.seqFile.clear();
            ItchVenueFeed feed(noSeq);
            CHECK(!feed.start(err));
            CHECK(err.find("seqFile") != std::string::npos);
        }
        {
            ItchVenueFeed feed(cfg);
            CHECK(feed.start(err));
            feed.publishSystemEvent(ITCH_SE_START_OF_MARKET);
            feed.stop();
        }
        ItchVenueFeedConfig other = cfg;           // another session, same store
        other.session = "OTHER";
        std::remove(other.seqFile.c_str());
        ItchVenueFeed feed(other);
        CHECK(!feed.start(err));
        CHECK(err.find(cfg.retransmitStoreFile) != std::string::npos);
        std::remove(cfg.seqFile.c_str());
        std::remove(cfg.retransmitStoreFile.c_str());
    } END
}

// Not a gate: prints what record() costs the publishing thread.
void test_RecordCost() {
    TEST(RecordCost) {
        constexpr uint64_t kN = 200000;
        std::vector<std::string> msgs;
        for (uint64_t s = 1; s <= 64; ++s) msgs.push_back(messageFor(s));
        auto timeRecords = [&](MoldPacketJournal& j) {
            const auto t0 = std::chrono::steady_clock::now();
            for (uint64_t seq = 1; seq <= kN; ++seq) {
                const std::string& m = msgs[seq % msgs.size()];
                j.record(seq, m.data(), static_cast<uint16_t>(m.size()));
            }
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t0).count();
            return static_cast<double>(ns) / kN;
        };
        MoldPacketJournal memory(1 << 16);
        const double inMemory = timeRecords(memory);
        const std::string path = freshPath("mold_store_cost");
        MoldPacketJournal stored(1 << 16);
        std::string err;
        CHECK(stored.openStore(path, "VENUE", 1, err));
        const double fileBacked = timeRecords(stored);
        CHECK(stored.size() == kN && !stored.storeFailed());
        std::cout << "[record() x" << kN << ": in memory " << inMemory << " ns, file-backed "
                  << fileBacked << " ns per message] " << std::flush;
        stored.closeStore();
        std::remove(path.c_str());
    } END
}

int main() {
    std::cout << "Running MoldStoreTest\n";
    test_StoreServesBeyondMemoryCapacity();
    test_StoreSurvivesReopen();
    test_StoreRefusesWhatItCannotServe();
    test_StoreCutsTornTail();
    test_HoleAfterCrashIsUnavailableNotPending();
    test_UnwritableStoreAnswersUnavailable();
    test_FeedRestartServesPreRestartRange();
    test_FeedCrashHoleAnsweredWithEndOfSession();
    test_FeedRefusesStoreItCannotUse();
    test_RecordCost();
    std::cout << "\n" << tests_passed << " passed, " << tests_failed << " failed\n";
    return tests_failed > 0 ? 1 : 0;
}
