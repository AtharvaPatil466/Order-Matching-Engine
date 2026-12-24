// OrderEngineItchFlagsTest — OrderEngine's --itch-* flags fail closed.
//
// The feed is off unless --itch-dest names where to publish. With it on, every
// other value is checked before the journal is replayed, and a bad one refuses
// to boot with a message naming its flag; so does a feed option given without a
// feed, which would otherwise change nothing while looking as if it had taken
// effect. validateItchFeed (ConfigValidator.h) is checked rule by rule, then the
// binary is run to show it applies them from flags and the environment, and
// that a valid feed boots and publishes.

#include "ConfigValidator.h"
#include "TempPath.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace OrderMatcher;

namespace {

ItchFeedSettings check(const ItchFeedFlags& f, bool journalWaived, ConfigValidationResult& vr) {
    return validateItchFeed(f, journalWaived, vr);
}

// The one error a single bad value must produce.
std::string onlyError(const ItchFeedFlags& f, bool journalWaived = true) {
    ConfigValidationResult vr;
    check(f, journalWaived, vr);
    if (vr.errors.size() != 1) return "expected one error, got " + std::to_string(vr.errors.size());
    return vr.errors.front();
}

bool mentions(const std::string& text, const std::string& what) {
    return text.find(what) != std::string::npos;
}

ItchFeedFlags withDest() {
    ItchFeedFlags f;
    f.dest = "127.0.0.1:26400";
    return f;
}

}  // namespace

TEST(ItchFeedFlags, OffUnlessADestinationIsSet) {
    ConfigValidationResult vr;
    EXPECT_FALSE(check({}, false, vr).enabled);
    EXPECT_TRUE(vr.ok);
}

TEST(ItchFeedFlags, ADestinationAloneTakesTheDefaults) {
    ConfigValidationResult vr;
    const ItchFeedSettings s = check(withDest(), /*journalWaived=*/true, vr);
    ASSERT_TRUE(vr.ok) << vr.errors.front();
    EXPECT_TRUE(s.enabled);
    EXPECT_EQ(s.destIp, "127.0.0.1");
    EXPECT_EQ(s.destPort, 26400);
    EXPECT_EQ(s.session, std::string(kDefaultItchSession));
    EXPECT_EQ(s.ttl, 1);
    EXPECT_EQ(s.retransmitPort, 0);
    EXPECT_EQ(s.retransmitBind, "127.0.0.1");
    EXPECT_EQ(s.seqFile, "");
    EXPECT_EQ(s.storeFile, "");
    EXPECT_EQ(s.requestPort, 0);
    EXPECT_EQ(s.requestBind, "127.0.0.1");
    EXPECT_EQ(s.snapshotPort, 0);
    EXPECT_EQ(s.snapshotBind, "127.0.0.1");
    EXPECT_EQ(s.heartbeatMs, 1000u);
}

TEST(ItchFeedFlags, EveryValueIsTakenWhenValid) {
    ItchFeedFlags f = withDest();
    f.session = "ABCDEFGHIJ";
    f.seqFile = uniqueTempPath("itch_flags.seq");
    f.retransmitPort = "26401";
    f.retransmitBind = "0.0.0.0";
    f.ttl = "255";
    f.store = uniqueTempPath("itch_flags.store");
    f.requestPort = "26402";
    f.requestBind = "10.0.0.1";
    f.snapshotPort = "26403";
    f.snapshotBind = "0.0.0.0";
    f.heartbeatMs = "0";
    ConfigValidationResult vr;
    const ItchFeedSettings s = check(f, /*journalWaived=*/false, vr);
    ASSERT_TRUE(vr.ok) << vr.errors.front();
    EXPECT_EQ(s.session, "ABCDEFGHIJ");
    EXPECT_EQ(s.seqFile, f.seqFile);
    EXPECT_EQ(s.retransmitPort, 26401);
    EXPECT_EQ(s.retransmitBind, "0.0.0.0");
    EXPECT_EQ(s.ttl, 255);
    EXPECT_EQ(s.storeFile, f.store);
    EXPECT_EQ(s.requestPort, 26402);
    EXPECT_EQ(s.requestBind, "10.0.0.1");
    EXPECT_EQ(s.snapshotPort, 26403);
    EXPECT_EQ(s.snapshotBind, "0.0.0.0");
    EXPECT_EQ(s.heartbeatMs, 0u);   // heartbeats off
}

TEST(ItchFeedFlags, ABadDestinationIsRefused) {
    for (const char* bad : {"127.0.0.1", "127.0.0.1:0", "127.0.0.1:65536", "localhost:26400",
                            ":26400", "127.0.0.1:26400x", "127.0.0.1:-1", "256.0.0.1:26400"}) {
        ItchFeedFlags f;
        f.dest = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-dest")) << bad;
    }
}

TEST(ItchFeedFlags, ASecondLineIsAnotherDestination) {
    ItchFeedFlags f;
    f.dest = "239.1.1.1:26400";
    f.destB = "239.1.1.2:26410";
    f.interfaceA = "10.0.0.1";
    f.interfaceB = "10.0.1.1";
    ConfigValidationResult vr;
    const ItchFeedSettings s = check(f, true, vr);
    ASSERT_TRUE(vr.ok) << vr.errors.front();
    EXPECT_EQ(s.destIpB, "239.1.1.2");
    EXPECT_EQ(s.destPortB, 26410);
    EXPECT_EQ(s.interfaceA, "10.0.0.1");
    EXPECT_EQ(s.interfaceB, "10.0.1.1");

    f = withDest();
    for (const char* bad : {"239.1.1.2", "239.1.1.2:0", "localhost:1", "239.1.1.2:26410x"}) {
        f.destB = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-dest-b")) << bad;
    }
    f.destB = f.dest;
    EXPECT_TRUE(mentions(onlyError(f), "the same as --itch-dest"));
}

// The interface is a multicast setting: on a unicast line it would change nothing.
TEST(ItchFeedFlags, AnInterfaceNeedsAMulticastLineOfItsOwn) {
    ItchFeedFlags f = withDest();
    f.interfaceA = "10.0.0.1";
    EXPECT_TRUE(mentions(onlyError(f), "--itch-interface"));
    f.dest = "239.1.1.1:26400";
    f.interfaceA = "eth0";
    EXPECT_TRUE(mentions(onlyError(f), "not an IPv4 address"));
    f.interfaceA = "";
    f.interfaceB = "10.0.0.1";
    EXPECT_TRUE(mentions(onlyError(f), "--itch-interface-b"));
    f.destB = "127.0.0.1:26410";
    EXPECT_TRUE(mentions(onlyError(f), "--itch-interface-b"));
}

TEST(ItchFeedFlags, ASessionMustFitMoldUdp64sTenPrintableCharacters) {
    for (const char* bad : {"ABCDEFGHIJK", "A B", "TAB\tX"}) {
        ItchFeedFlags f = withDest();
        f.session = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-session")) << bad;
    }
}

// Rule 13.12: two primaries must never number messages in one session.
TEST(ItchFeedFlags, AReplicatedNodesFeedHasASessionAndFilesForEachTerm) {
    ItchFeedFlags f = withDest();
    f.replicated = true;
    f.seqFile = uniqueTempPath("itch_term.seq");
    f.store = uniqueTempPath("itch_term.store");
    ConfigValidationResult vr;
    ItchFeedSettings s = check(f, /*journalWaived=*/false, vr);
    ASSERT_TRUE(vr.ok) << vr.errors.front();
    ItchFeedSettings later = s;
    std::string error;
    ASSERT_TRUE(itchFeedOfTerm(s, 7, error)) << error;
    EXPECT_EQ(s.session, "OB000007");
    EXPECT_EQ(s.seqFile, f.seqFile + ".OB000007");
    EXPECT_EQ(s.storeFile, f.store + ".OB000007");
    ASSERT_TRUE(itchFeedOfTerm(later, 10, error)) << error;
    EXPECT_GT(later.session, s.session) << "a later term must sort after an earlier one";

    f.session = "ABCD";   // with six digits, the ten the wire has
    s = check(f, false, vr);
    ASSERT_TRUE(vr.ok) << vr.errors.front();
    ASSERT_TRUE(itchFeedOfTerm(s, 999999, error)) << error;
    EXPECT_EQ(s.session, "ABCD999999");
    s.session = "ABCD";
    EXPECT_FALSE(itchFeedOfTerm(s, 1000000, error)) << "a seventh digit would be cut on the wire";
    f.session = "ABCDE";
    EXPECT_TRUE(mentions(onlyError(f, false), "--itch-session"));
}

TEST(ItchFeedFlags, ASequenceFileIsRequiredWithAJournal) {
    EXPECT_TRUE(mentions(onlyError(withDest(), /*journalWaived=*/false), "--itch-seq-file"));

    ItchFeedFlags f = withDest();
    f.seqFile = "/nonexistent-dir-for-itch-flags/feed.seq";
    EXPECT_TRUE(mentions(onlyError(f), "--itch-seq-file"));
}

TEST(ItchFeedFlags, RetransmissionPortBindAndTtlAreChecked) {
    for (const char* bad : {"abc", "65536", "-1"}) {
        ItchFeedFlags f = withDest();
        f.retransmitPort = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-retransmit-port")) << bad;
    }
    {
        ItchFeedFlags f = withDest();
        f.retransmitPort = "26401";
        f.retransmitBind = "localhost";
        EXPECT_TRUE(mentions(onlyError(f), "--itch-retransmit-bind"));
    }
    {
        ItchFeedFlags f = withDest();   // a bind with no service does nothing
        f.retransmitBind = "127.0.0.1";
        EXPECT_TRUE(mentions(onlyError(f), "no retransmission service"));
    }
    for (const char* bad : {"256", "-1", "x", "1.5"}) {
        ItchFeedFlags f = withDest();
        f.ttl = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-ttl")) << bad;
    }
}

// The store is numbered in the feed's session, which only the sequence file
// carries across a restart: without one a restart would number from 1 into a
// store that already holds 1.
TEST(ItchFeedFlags, AStoreNeedsASequenceFileOfItsOwnInAWritableDirectory) {
    {
        ItchFeedFlags f = withDest();
        f.store = uniqueTempPath("itch_flags.store");
        const std::string e = onlyError(f, /*journalWaived=*/true);
        EXPECT_TRUE(mentions(e, "--itch-store needs --itch-seq-file")) << e;
    }
    {
        ItchFeedFlags f = withDest();
        f.seqFile = uniqueTempPath("itch_flags.seq");
        f.store = "/nonexistent-dir-for-itch-flags/feed.store";
        EXPECT_TRUE(mentions(onlyError(f), "--itch-store '/nonexistent-dir-for-itch-flags"));
    }
    {
        ItchFeedFlags f = withDest();
        f.seqFile = uniqueTempPath("itch_flags.seq");
        f.store = f.seqFile;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-store is the sequence file"));
    }
}

// The UDP re-request server (Rule 13.8) and the snapshot service (Rule 13.11)
// take a port and a bind like the retransmission service: 0 runs none, the
// bind is loopback unless set, and a bind with no service is refused.
TEST(ItchFeedFlags, RequestAndSnapshotPortsAndBindsAreChecked) {
    struct Service {
        std::string ItchFeedFlags::*port;
        std::string ItchFeedFlags::*bind;
        const char* portFlag;
        const char* bindFlag;
        const char* none;
    };
    for (const Service& svc :
         {Service{&ItchFeedFlags::requestPort, &ItchFeedFlags::requestBind, "--itch-request-port",
                  "--itch-request-bind", "no UDP re-request server"},
          Service{&ItchFeedFlags::snapshotPort, &ItchFeedFlags::snapshotBind,
                  "--itch-snapshot-port", "--itch-snapshot-bind", "no snapshot service"}}) {
        for (const char* bad : {"abc", "65536", "-1"}) {
            ItchFeedFlags f = withDest();
            f.*svc.port = bad;
            EXPECT_TRUE(mentions(onlyError(f), std::string(svc.portFlag) + " '" + bad + "'")) << bad;
        }
        {
            ItchFeedFlags f = withDest();
            f.*svc.port = "26402";
            f.*svc.bind = "localhost";
            EXPECT_TRUE(mentions(onlyError(f), std::string(svc.bindFlag) + " 'localhost'"));
        }
        {
            ItchFeedFlags f = withDest();
            f.*svc.bind = "127.0.0.1";
            EXPECT_TRUE(mentions(onlyError(f), svc.none)) << svc.bindFlag;
        }
        {
            ItchFeedFlags f = withDest();
            f.*svc.port = "0";
            f.*svc.bind = "127.0.0.1";
            EXPECT_TRUE(mentions(onlyError(f), svc.none)) << svc.bindFlag;
        }
    }
}

TEST(ItchFeedFlags, TheHeartbeatIntervalIsMillisecondsUpToAMinute) {
    for (const char* bad : {"abc", "-1", "1.5", "60001", "99999999999"}) {
        ItchFeedFlags f = withDest();
        f.heartbeatMs = bad;
        EXPECT_TRUE(mentions(onlyError(f), std::string("--itch-heartbeat-ms '") + bad + "'")) << bad;
    }
    ItchFeedFlags f = withDest();
    f.heartbeatMs = "60000";
    ConfigValidationResult vr;
    EXPECT_EQ(check(f, true, vr).heartbeatMs, 60000u);
    EXPECT_TRUE(vr.ok);
}

TEST(ItchFeedFlags, AFeedOptionWithoutAFeedIsRefused) {
    ItchFeedFlags f;
    f.session = "X";
    f.ttl = "2";
    ConfigValidationResult vr;
    check(f, true, vr);
    ASSERT_EQ(vr.errors.size(), 2u);
    EXPECT_TRUE(mentions(vr.errors[0], "--itch-session is set but the ITCH feed is off"));
    EXPECT_TRUE(mentions(vr.errors[1], "--itch-ttl is set but the ITCH feed is off"));

    ItchFeedFlags tier2;
    tier2.store = "x";
    tier2.requestPort = "1";
    tier2.requestBind = "127.0.0.1";
    tier2.snapshotPort = "1";
    tier2.snapshotBind = "127.0.0.1";
    tier2.heartbeatMs = "5";
    tier2.destB = "239.1.1.2:26410";
    tier2.interfaceA = "10.0.0.1";
    tier2.interfaceB = "10.0.0.1";
    ConfigValidationResult vr2;
    check(tier2, true, vr2);
    EXPECT_EQ(vr2.errors.size(), 9u);
    for (const char* flag : {"--itch-dest-b", "--itch-interface", "--itch-interface-b",
                             "--itch-store", "--itch-request-port", "--itch-request-bind",
                             "--itch-snapshot-port", "--itch-snapshot-bind", "--itch-heartbeat-ms"}) {
        const bool named = std::any_of(vr2.errors.begin(), vr2.errors.end(), [&](const std::string& e) {
            return mentions(e, std::string(flag) + " is set but the ITCH feed is off");
        });
        EXPECT_TRUE(named) << flag;
    }
}

// ── The binary ─────────────────────────────────────────────────────────────

namespace {

struct EngineRun {
    int exitCode = -1;   // -1: still running at the deadline (it did not refuse)
    std::string output;
};

// OrderEngine with `args`, waived controls and no ITCH environment except `env`;
// stdout and stderr together. Once `stopWhen` holds, it gets SIGTERM.
EngineRun runEngine(const std::vector<std::string>& args,
              const std::vector<std::pair<std::string, std::string>>& env = {},
              const std::function<bool()>& stopWhen = {}) {
    const std::string log = uniqueTempPath("itch_flags_run.log");
    const pid_t pid = fork();
    if (pid == 0) {
        for (const char* v : {"OB_CONFIG_PATH", "OB_JOURNAL_PATH", "OB_ITCH_DEST", "OB_ITCH_SESSION",
                              "OB_ITCH_SEQ_FILE", "OB_ITCH_RETRANSMIT_PORT",
                              "OB_ITCH_RETRANSMIT_BIND", "OB_ITCH_TTL", "OB_ITCH_STORE",
                              "OB_ITCH_REQUEST_PORT", "OB_ITCH_REQUEST_BIND",
                              "OB_ITCH_SNAPSHOT_PORT", "OB_ITCH_SNAPSHOT_BIND",
                              "OB_ITCH_HEARTBEAT_MS", "OB_SESSION_SCHEDULE"})
            unsetenv(v);
        for (const char* v : {"OB_NO_PRICE_BAND", "OB_NO_RISK_LIMITS", "OB_NO_PARTICIPANT_AUTH",
                              "OB_ADMIN_NO_AUTH"})
            setenv(v, "1", 1);
        for (const auto& [k, v] : env) setenv(k.c_str(), v.c_str(), 1);
        const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) _exit(126);
        dup2(fd, 1);
        dup2(fd, 2);
        std::vector<const char*> argv{ORDER_ENGINE_BIN, "--gateway-port", "0", "--port", "0"};
        for (const std::string& a : args) argv.push_back(a.c_str());
        argv.push_back(nullptr);
        execv(ORDER_ENGINE_BIN, const_cast<char* const*>(argv.data()));
        _exit(127);
    }
    EngineRun run;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    int status = 0;
    bool stopping = false;
    while (waitpid(pid, &status, WNOHANG) != pid) {
        if (!stopping && stopWhen && stopWhen()) {
            stopping = true;
            kill(pid, SIGTERM);
        }
        if (std::chrono::steady_clock::now() > deadline) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            status = -1;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (status != -1 && WIFEXITED(status)) run.exitCode = WEXITSTATUS(status);
    std::ifstream in(log);
    std::stringstream text;
    text << in.rdbuf();
    run.output = text.str();
    std::remove(log.c_str());
    return run;
}

}  // namespace

TEST(OrderEngineItchFlags, HelpListsEveryItchFlag) {
    const EngineRun r = runEngine({"--no-journal", "--help"});
    EXPECT_EQ(r.exitCode, 0);
    for (const char* flag : {"--itch-dest", "--itch-dest-b", "--itch-interface", "--itch-interface-b",
                             "--itch-session", "--itch-seq-file",
                             "--itch-retransmit-port", "--itch-retransmit-bind", "--itch-ttl",
                             "--itch-store", "--itch-request-port", "--itch-request-bind",
                             "--itch-snapshot-port", "--itch-snapshot-bind", "--itch-heartbeat-ms"})
        EXPECT_TRUE(mentions(r.output, flag)) << flag;
}

TEST(OrderEngineItchFlags, ABadValueRefusesToBootNamingItsFlag) {
    const EngineRun r = runEngine({"--no-journal", "--itch-dest", "127.0.0.1:26400", "--itch-ttl", "300"});
    EXPECT_EQ(r.exitCode, 1) << r.output;
    EXPECT_TRUE(mentions(r.output, "--itch-ttl '300'")) << r.output;
}

TEST(OrderEngineItchFlags, AJournalWithoutASequenceFileRefusesToBoot) {
    const std::string journal = uniqueTempPath("itch_flags.wal");
    std::remove(journal.c_str());
    const EngineRun r = runEngine({"--journal", journal, "--itch-dest", "127.0.0.1:26400"});
    EXPECT_EQ(r.exitCode, 1) << r.output;
    EXPECT_TRUE(mentions(r.output, "--itch-seq-file: required with a journal")) << r.output;
    std::remove(journal.c_str());
}

TEST(OrderEngineItchFlags, AFeedOptionWithoutAFeedRefusesToBoot) {
    const EngineRun r = runEngine({"--no-journal", "--itch-session", "X"});
    EXPECT_EQ(r.exitCode, 1) << r.output;
    EXPECT_TRUE(mentions(r.output, "--itch-session is set but the ITCH feed is off")) << r.output;
}

TEST(OrderEngineItchFlags, TheEnvironmentIsReadLikeTheFlag) {
    const EngineRun r = runEngine({"--no-journal"}, {{"OB_ITCH_DEST", "not-an-address"}});
    EXPECT_EQ(r.exitCode, 1) << r.output;
    EXPECT_TRUE(mentions(r.output, "--itch-dest 'not-an-address'")) << r.output;

    const EngineRun hb = runEngine({"--no-journal", "--itch-dest", "127.0.0.1:26400"},
                                   {{"OB_ITCH_HEARTBEAT_MS", "soon"}});
    EXPECT_EQ(hb.exitCode, 1) << hb.output;
    EXPECT_TRUE(mentions(hb.output, "--itch-heartbeat-ms 'soon'")) << hb.output;
}

// Each tier-2 refusal reaches the binary and names its flag.
TEST(OrderEngineItchFlags, EveryTier2RefusalRefusesToBootNamingItsFlag) {
    const std::vector<std::string> feed{"--no-journal", "--itch-dest", "127.0.0.1:26400"};
    const auto with = [&](std::initializer_list<std::string> more) {
        std::vector<std::string> a = feed;
        a.insert(a.end(), more);
        return a;
    };
    const std::pair<std::vector<std::string>, std::string> cases[] = {
        {with({"--itch-store", uniqueTempPath("itch_flags.store")}),
         "--itch-store needs --itch-seq-file"},
        {with({"--itch-request-port", "x"}), "--itch-request-port 'x'"},
        {with({"--itch-request-bind", "127.0.0.1"}), "no UDP re-request server"},
        {with({"--itch-snapshot-port", "70000"}), "--itch-snapshot-port '70000'"},
        {with({"--itch-snapshot-bind", "127.0.0.1"}), "no snapshot service"},
        {with({"--itch-heartbeat-ms", "-5"}), "--itch-heartbeat-ms '-5'"},
        {{"--no-journal", "--itch-snapshot-port", "26403"},
         "--itch-snapshot-port is set but the ITCH feed is off"},
    };
    for (const auto& [args, want] : cases) {
        const EngineRun r = runEngine(args);
        EXPECT_EQ(r.exitCode, 1) << want << "\n" << r.output;
        EXPECT_TRUE(mentions(r.output, want)) << want << "\n" << r.output;
    }
}

// A valid feed boots, publishes its start of day to --itch-dest, and stops
// cleanly on SIGTERM. (OrderEngineItchFeedTest checks what it publishes.)
TEST(OrderEngineItchFlags, AValidFeedBootsAndPublishes) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(fd, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(at);
    ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof(at)), 0);
    ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&at), &len), 0);
    const std::string dest = "127.0.0.1:" + std::to_string(ntohs(at.sin_port));

    bool heard = false;
    const EngineRun r = runEngine({"--no-journal", "--itch-dest", dest}, {}, [&] {
        uint8_t buf[2048];
        heard = heard || ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0;
        return heard;
    });
    ::close(fd);
    EXPECT_TRUE(heard) << "no datagram reached " << dest << "\n" << r.output;
    EXPECT_EQ(r.exitCode, 0) << r.output;
    EXPECT_TRUE(mentions(r.output, "[ITCH] Publishing ITCH 5.0 over MoldUDP64 to " + dest))
        << r.output;
}

// Every service the feed runs says where at boot, as retransmission does.
// Ports 32760-32767 (lane binary's range; OrderEngineItchTier2Test has the rest).
TEST(OrderEngineItchFlags, EachServicePrintsWhereItListens) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(fd, 0);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(at);
    ASSERT_EQ(::bind(fd, reinterpret_cast<sockaddr*>(&at), sizeof(at)), 0);
    ASSERT_EQ(::getsockname(fd, reinterpret_cast<sockaddr*>(&at), &len), 0);
    const std::string dest = "127.0.0.1:" + std::to_string(ntohs(at.sin_port));
    const auto heard = [fd] {   // the start of day went out: boot is over
        uint8_t buf[2048];
        return ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT) > 0;
    };

    const std::string seq = uniqueTempPath("itch_flags_svc.seq");
    const std::string store = uniqueTempPath("itch_flags_svc.store");
    EngineRun r;
    for (int p = 32760; p + 2 <= 32767; p += 3) {   // two tries, three ports each
        std::remove(seq.c_str());
        std::remove(store.c_str());
        const std::string retransmit = std::to_string(p), request = std::to_string(p + 1),
                          snapshot = std::to_string(p + 2);
        r = runEngine({"--no-journal", "--itch-dest", dest, "--itch-seq-file", seq,
                       "--itch-store", store, "--itch-retransmit-port", retransmit,
                       "--itch-request-port", request, "--itch-snapshot-port", snapshot,
                       "--itch-heartbeat-ms", "250"},
                      {}, heard);
        if (r.exitCode != 0) continue;   // a port was taken; the next try uses others
        EXPECT_TRUE(mentions(r.output, "retransmission on 127.0.0.1:" + retransmit)) << r.output;
        EXPECT_TRUE(mentions(r.output, "UDP re-request on 127.0.0.1:" + request)) << r.output;
        EXPECT_TRUE(mentions(r.output, "snapshots on 127.0.0.1:" + snapshot)) << r.output;
        EXPECT_TRUE(mentions(r.output, "store " + store)) << r.output;
        EXPECT_TRUE(mentions(r.output, "heartbeat every 250 ms")) << r.output;
        break;
    }
    ::close(fd);
    EXPECT_EQ(r.exitCode, 0) << r.output;
    std::remove(seq.c_str());
    std::remove(store.c_str());
}
