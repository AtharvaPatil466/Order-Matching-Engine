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
}

TEST(ItchFeedFlags, EveryValueIsTakenWhenValid) {
    ItchFeedFlags f = withDest();
    f.session = "ABCDEFGHIJ";
    f.seqFile = uniqueTempPath("itch_flags.seq");
    f.retransmitPort = "26401";
    f.retransmitBind = "0.0.0.0";
    f.ttl = "255";
    ConfigValidationResult vr;
    const ItchFeedSettings s = check(f, /*journalWaived=*/false, vr);
    ASSERT_TRUE(vr.ok) << vr.errors.front();
    EXPECT_EQ(s.session, "ABCDEFGHIJ");
    EXPECT_EQ(s.seqFile, f.seqFile);
    EXPECT_EQ(s.retransmitPort, 26401);
    EXPECT_EQ(s.retransmitBind, "0.0.0.0");
    EXPECT_EQ(s.ttl, 255);
}

TEST(ItchFeedFlags, ABadDestinationIsRefused) {
    for (const char* bad : {"127.0.0.1", "127.0.0.1:0", "127.0.0.1:65536", "localhost:26400",
                            ":26400", "127.0.0.1:26400x", "127.0.0.1:-1", "256.0.0.1:26400"}) {
        ItchFeedFlags f;
        f.dest = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-dest")) << bad;
    }
}

TEST(ItchFeedFlags, ASessionMustFitMoldUdp64sTenPrintableCharacters) {
    for (const char* bad : {"ABCDEFGHIJK", "A B", "TAB\tX"}) {
        ItchFeedFlags f = withDest();
        f.session = bad;
        EXPECT_TRUE(mentions(onlyError(f), "--itch-session")) << bad;
    }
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

TEST(ItchFeedFlags, AFeedOptionWithoutAFeedIsRefused) {
    ItchFeedFlags f;
    f.session = "X";
    f.ttl = "2";
    ConfigValidationResult vr;
    check(f, true, vr);
    ASSERT_EQ(vr.errors.size(), 2u);
    EXPECT_TRUE(mentions(vr.errors[0], "--itch-session is set but the ITCH feed is off"));
    EXPECT_TRUE(mentions(vr.errors[1], "--itch-ttl is set but the ITCH feed is off"));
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
                              "OB_ITCH_RETRANSMIT_BIND", "OB_ITCH_TTL", "OB_SESSION_SCHEDULE"})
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
    for (const char* flag : {"--itch-dest", "--itch-session", "--itch-seq-file",
                             "--itch-retransmit-port", "--itch-retransmit-bind", "--itch-ttl"})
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
