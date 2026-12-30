#include "MatchingEngine.h"
#include "AlertDispatcher.h"
#include "AdminServer.h"
#include "CliFlags.h"
#include "Config.h"
#include "ConfigValidator.h"
#include "DiskWatch.h"
#include "FailureWatch.h"
#include "ItchVenueFeed.h"
#include "Journal.h"
#include "JournalBoot.h"
#include "MarketDataPublisher.h"
#include "Metrics.h"
#include "MultiplexListener.h"
#include "ParticipantAuth.h"
#include "QueuedLogSink.h"
#include "QuorumCore.h"
#include "ReplicationNode.h"
#include "ReportRebuild.h"
#include "SessionScheduler.h"
#include "QuorumGate.h"
#include "ShutdownDeadline.h"
#include "StallWatch.h"
#include "Standby.h"
#include "WitnessJournal.h"
#include "TcpGateway.h"

#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace OrderMatcher;

static std::atomic<bool> g_running{true};
static std::atomic<bool> g_reload_config{false};

void signalHandler(int) {
    g_running.store(false, std::memory_order_release);
}

void sighupHandler(int) {
    g_reload_config.store(true, std::memory_order_release);
}

namespace {

// H7: participant credentials. A separate file, not engine.conf — same reasoning
// as the admin token: the main config travels into tickets and chat logs, and
// secrets should not travel with it.
//
// Required, not optional. This is the order-entry port; an operator who forgets
// the credentials file should find out at startup, not from an incident review.
// Opting out stays available and has to be deliberate. False once it has said
// why the engine cannot start.
bool loadParticipantAuth(const std::string& credPath, bool authDisabled, ParticipantAuth& auth) {
    if (!credPath.empty()) {
        if (ParticipantAuth::fileIsOverlyPermissive(credPath)) {
            std::cerr << "[Auth] WARNING: " << credPath
                      << " is readable by group or other. Secrets in a "
                         "world-readable file are not secrets; chmod 600 it.\n";
        }
        std::string err;
        const int n = auth.loadFromFile(credPath, &err);
        if (n < 0) {
            std::cerr << "[Auth] FATAL: " << err << "\n";
            return false;
        }
        // A file of nothing but comments parses cleanly and yields no
        // credentials, so enabled() is false and the gateway would take each
        // claimed identity on trust. A fail-open on a control that WAS
        // configured is worse than one that was forgotten, because nothing in
        // the log looks wrong.
        if (n == 0) {
            std::cerr << "[Auth] FATAL: " << credPath
                      << " parsed cleanly but contains no credentials.\n"
                      << "        Every line was blank or a comment. Starting would\n"
                      << "        leave the order-entry port accepting any claimed\n"
                      << "        participant id.\n"
                      << "        Add a credential as user:secret:id[,id...], or pass\n"
                      << "        --no-participant-auth (OB_NO_PARTICIPANT_AUTH=1) to\n"
                      << "        accept every claimed identity on purpose.\n";
            return false;
        }
        std::cout << "[Auth] Loaded " << n << " participant credential(s) from "
                  << credPath << "\n";
        return true;
    }
    if (authDisabled) {
        std::cout << "[Auth] Participant auth explicitly disabled via "
                     "--no-participant-auth. Every identity on the order port is "
                     "taken on trust.\n";
        return true;
    }
    std::cerr << "[Auth] FATAL: no participant credentials configured.\n"
              << "        Set --participant-credentials /path/to/file\n"
              << "        (OB_PARTICIPANT_CREDENTIALS), one credential per\n"
              << "        line as user:secret:id[,id...], or pass\n"
              << "        --no-participant-auth (OB_NO_PARTICIPANT_AUTH=1)\n"
              << "        to accept every claimed identity on purpose.\n";
    return false;
}

// A worker or a report-store sync that does not finish would hang the engine's own
// stop as well, and a final checkpoint must not be written around it. So the process
// ends here, as a kill -9 would end it: the journal has every order that was
// acknowledged.
void stopOrderPortOrExit(TcpGateway& gateway) {
    if (gateway.stop()) return;
    std::cerr << "[Engine] FATAL: a worker or the report store did not finish, most likely stuck in a "
                 "disk write. Exiting without a final checkpoint;\n"
                 "         the next start replays the journal (docs/Runbook.md §5)." << std::endl;
    obSink().flush(kLogFlushLimit);
    std::_Exit(1);
}

}  // namespace

int main(int argc, char* argv[]) {
    // To a file or a pipe, as under Docker or systemd, stdout is otherwise held
    // back until some later line fills the buffer.
    std::cout << std::unitbuf;
    std::cout << "╔═══════════════════════════════════════════════════╗\n"
              << "║   Low-Latency Order Matching Engine v3.0          ║\n"
              << "║   Thread-Per-Symbol | Admin Server | Production   ║\n"
              << "╚═══════════════════════════════════════════════════╝\n\n";

    // ── CLI / env parsing ─────────────────────────────────────────────
    // Every flag this binary reads, in one table: the unknown-argument check
    // and --help both come from it. A flag read below but missing here is
    // refused at startup, so the two cannot drift apart silently.
    static constexpr CliFlag kFlags[] = {
        {"--threads", "N", "worker threads (default 4)"},
        {"--symbols", "S", "symbols 0..S-1 (default 4)"},
        {"--port", "P", "admin HTTP port (default 8080)"},
        {"--admin-bind", "ADDR", "admin listen address (default 127.0.0.1) [OB_ADMIN_BIND]"},
        {"--admin-token", "TOKEN", "admin bearer token [OB_ADMIN_TOKEN]"},
        {"--admin-no-auth", nullptr, "run the admin port without a token [OB_ADMIN_NO_AUTH=1]"},
        {"--gateway-port", "P", "order-entry port, 0 picks a free one (default 9001) [OB_GATEWAY_PORT]"},
        {"--gateway-bind", "ADDR", "order-entry listen address (default 127.0.0.1) [OB_GATEWAY_BIND]"},
        {"--gateway-allow-plaintext", nullptr,
         "let --gateway-bind leave loopback: logins and orders cross the network unencrypted "
         "[OB_GATEWAY_ALLOW_PLAINTEXT=1]"},
        {"--participant-credentials", "FILE",
         "credentials, one per line as user:secret:id[,id...] [OB_PARTICIPANT_CREDENTIALS]"},
        {"--no-participant-auth", nullptr,
         "accept every claimed identity on the order port [OB_NO_PARTICIPANT_AUTH=1]"},
        {"--config", "PATH", "config file, re-read on SIGHUP [OB_CONFIG_PATH]"},
        {"--journal", "PATH", "journal file, replayed at boot [OB_JOURNAL_PATH]"},
        {"--journal-max-mb", "MB", "checkpoint past this size [OB_JOURNAL_MAX_SIZE_MB]"},
        {"--journal-sync", "group|immediate",
         "sync appends in groups or one by one; answers wait for the sync either way "
         "(default group) [OB_JOURNAL_SYNC]"},
        {"--no-journal", nullptr,
         "run with no journal: every acked order is lost on restart [OB_NO_JOURNAL=1]"},
        {"--no-price-band", nullptr,
         "let a symbol with no configured band centre it on its first rest [OB_NO_PRICE_BAND=1]"},
        {"--no-risk-limits", nullptr,
         "serve participants that have no position limit [OB_NO_RISK_LIMITS=1]"},
        {"--replay-legacy-journal", nullptr,
         "replay a journal from a build that seeded orders [OB_REPLAY_LEGACY_JOURNAL=1]"},
        {"--session-schedule", "PRE,OPEN,CLOSE_AUCTION,CLOSE",
         "session timetable, HH:MM UTC; the close cancels DAY orders [OB_SESSION_SCHEDULE]"},
        {"--itch-dest", "IPV4:PORT",
         "publish ITCH 5.0 over MoldUDP64 to this address; off unless set [OB_ITCH_DEST]"},
        {"--itch-dest-b", "IPV4:PORT",
         "send every datagram here too, a second copy for subscribers to take both "
         "[OB_ITCH_DEST_B]"},
        {"--itch-interface", "ADDR",
         "this host's address on the network --itch-dest's multicast leaves by (default: routed) "
         "[OB_ITCH_INTERFACE]"},
        {"--itch-interface-b", "ADDR", "the same for --itch-dest-b [OB_ITCH_INTERFACE_B]"},
        {"--itch-session", "S", "MoldUDP64 session, at most 10 characters (default OBENGINE); on "
                                "a node that replicates at most 4 (default OB), and the term "
                                "follows [OB_ITCH_SESSION]"},
        {"--itch-seq-file", "PATH",
         "where the feed keeps its sequence; required unless --no-journal [OB_ITCH_SEQ_FILE]"},
        {"--itch-retransmit-port", "P",
         "SoupBinTCP retransmission port; 0 runs none (default 0) [OB_ITCH_RETRANSMIT_PORT]"},
        {"--itch-retransmit-bind", "ADDR",
         "retransmission listen address (default 127.0.0.1) [OB_ITCH_RETRANSMIT_BIND]"},
        {"--itch-ttl", "N", "multicast TTL, 0 to 255 (default 1) [OB_ITCH_TTL]"},
        {"--itch-store", "PATH",
         "every message the feed sends, on disk, for re-requests across restarts; needs "
         "--itch-seq-file (default: the last 65536 in memory) [OB_ITCH_STORE]"},
        {"--itch-request-port", "P",
         "UDP MoldUDP64 re-request port; 0 runs none (default 0) [OB_ITCH_REQUEST_PORT]"},
        {"--itch-request-bind", "ADDR",
         "re-request listen address (default 127.0.0.1) [OB_ITCH_REQUEST_BIND]"},
        {"--itch-snapshot-port", "P",
         "SoupBinTCP book snapshot port for late joiners; 0 runs none (default 0) "
         "[OB_ITCH_SNAPSHOT_PORT]"},
        {"--itch-snapshot-bind", "ADDR",
         "snapshot listen address (default 127.0.0.1) [OB_ITCH_SNAPSHOT_BIND]"},
        {"--itch-heartbeat-ms", "MS",
         "heartbeat after this long with nothing sent, 0 to 60000; 0 sends none (default 1000) "
         "[OB_ITCH_HEARTBEAT_MS]"},
        {"--report-store", "PATH",
         "every execution report, numbered per participant, for resume and drop copy; off "
         "unless set [OB_REPORT_STORE]"},
        {"--cluster-id", "S",
         "the replicating pair's name, the same on both nodes; required with replication "
         "[OB_CLUSTER_ID]"},
        {"--node-id", "S",
         "this node's name in the pair; required with replication [OB_NODE_ID]"},
        {"--replicate-listen", "IPV4:PORT",
         "ship the journal to a standby that connects here; port 0 picks a free one; off unless "
         "set [OB_REPLICATE_LISTEN]"},
        {"--standby-of", "IPV4:PORT",
         "run as the standby of the primary shipping there: no order port until POST /promote "
         "[OB_STANDBY_OF]"},
        {"--peers", "ID=IPV4:PORT,...",
         "the other voting nodes of a quorum and where to dial each; this node listens on "
         "--replicate-listen and starts as a replica until POST /promote [OB_PEERS]"},
        {"--journal-only", nullptr,
         "with --peers: a witness, which votes and keeps the journal, runs no book and never "
         "trades; promoted, it only hands its records to an engine [OB_JOURNAL_ONLY=1]"},
        {"--replicate-allow-plaintext", nullptr,
         "let --replicate-listen, --standby-of or --peers leave loopback: every order crosses the network "
         "unencrypted, unauthenticated [OB_REPLICATE_ALLOW_PLAINTEXT=1]"},
        {"--role", "ROLE",
         "removed: any value refuses to boot; see --replicate-listen, --standby-of [OB_NODE_ROLE]"},
        {"--help", nullptr, "this message"},
    };
    if (const std::string err = cliArgsError(argc, argv, kFlags); !err.empty()) {
        std::cerr << "[Config] FATAL: " << err << " — refusing to start. See --help.\n";
        return 1;
    }

    size_t numThreads = 4;
    uint16_t adminPort = 8080;
    size_t numSymbols = 4;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--threads" && i + 1 < argc)
            numThreads = std::stoul(argv[++i]);
        else if (arg == "--port" && i + 1 < argc)
            adminPort = static_cast<uint16_t>(std::stoul(argv[++i]));
        else if (arg == "--symbols" && i + 1 < argc)
            numSymbols = std::stoul(argv[++i]);
        else if (arg == "--help") {
            std::cout << "Usage: OrderEngine [options]\n";
            printCliFlags(std::cout, kFlags);
            std::cout << "\nA flag wins over its [ENV] variable. Any other argument is refused.\n";
            return 0;
        }
    }

    // Signal handlers for graceful shutdown
    // A write to a peer that has gone must come back as EPIPE, never as a
    // signal that ends the engine. The sockets pass MSG_NOSIGNAL already; this
    // covers every other descriptor (the wake pipe, a closed stdout).
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);
    std::signal(SIGHUP, sighupHandler);

    // ── Config ───────────────────────────────────────────────────────
    Config cfg;
    const std::string configPath = flagOrEnv(argc, argv, "--config", "OB_CONFIG_PATH");
    // A config that cannot be read is fatal: starting on defaults would drop
    // every band and limit it names without a word.
    if (!configPath.empty()) {
        if (!cfg.loadFile(configPath)) {
            std::cerr << "[Config] FATAL: could not load " << configPath
                      << " — refusing to start.\n";
            return 1;
        }
        std::cout << "[Config] Loaded from " << configPath << "\n";
    }

    // Controls the order port does not run without unless each is waived by
    // name, like --no-participant-auth (review v2 row 2, SURF-1).
    const ControlWaivers waivers{
        flagOrEnvBool(argc, argv, "--no-price-band", "OB_NO_PRICE_BAND"),
        flagOrEnvBool(argc, argv, "--no-risk-limits", "OB_NO_RISK_LIMITS")};
    const bool journalWaived = flagOrEnvBool(argc, argv, "--no-journal", "OB_NO_JOURNAL");

    // ── Structured logging sink ──────────────────────────────────────
    // config/engine.conf.example has documented `log_sink = stderr | null`
    // since it was written, and nothing read the key: no production entry
    // point ever called setObSink(), so obSink() resolved to NullSink and
    // EVERY structured log in the engine went nowhere. That covers the events
    // an operator most needs — risk rejects, circuit-breaker trips, kill
    // switch sweeps, gateway disconnects, control-plane contention, an
    // undeliverable alert — all built, all discarded.
    //
    // Installed before validation and before the engine exists, so startup
    // problems are the first thing the sink sees.
    //
    // Default stays `null`, matching what the example file calls the
    // production default: obSinkActive() gates event construction on the hot
    // path, and a LogEvent heap-allocates per .kv(), which measures 5-8x on
    // matching latency. Turning logs on is an operator's decision; what was
    // wrong was that they could not make it.
    QueuedLogSink* queuedLog = nullptr;
    const std::string logSink = cfg.getString("log_sink", "null");
    if (logSink == "stderr") {
        queuedLog = &QueuedLogSink::create();
        setObSink(queuedLog);
        std::atexit([] { obSink().flush(kLogFlushLimit); });   // main returns in many places
        std::cout << "[Log] Structured sink: stderr (JSON)\n";
    } else if (logSink != "null" && !logSink.empty()) {
        std::cerr << "[Log] WARNING: unknown log_sink '" << logSink
                  << "' — expected 'stderr' or 'null'; logging stays off\n";
    }

    // ── Startup config validation (P3-7, fail-fast) ───────────────────
    // Validate every declared instrument / participant and the journal path
    // BEFORE constructing the engine. On ANY problem, print each one and
    // exit(1) — the engine never starts in a silently-degraded state.
    std::vector<int> workerCores;   // worker_cores, applied at startAsync
    {
        ConfigValidationResult vr = validateStartupConfig(cfg, numSymbols, waivers);

        // The journal we will actually open (--journal / OB_JOURNAL_PATH).
        const std::string resolvedJournal =
            flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH");
        if (resolvedJournal.empty() && !journalWaived) {
            vr.fail("no journal: set --journal PATH (OB_JOURNAL_PATH), or pass --no-journal "
                    "(OB_NO_JOURNAL=1) to run with every acknowledged order in memory only");
        }
        if (!resolvedJournal.empty() && !isJournalPathWritable(resolvedJournal)) {
            vr.fail("journal path '" + resolvedJournal +
                    "': " + notWritableReason());
        }

        // The role flag went with the first replication (roadmap 1.1 R1), which
        // fenced nothing. A node is a standby by --standby-of now, so a
        // deployment that still sets a role finds out here rather than running
        // as a node it did not ask for.
        const std::string requestedRole = flagOrEnv(argc, argv, "--role", "OB_NODE_ROLE");
        if (!requestedRole.empty()) {
            vr.fail("--role / OB_NODE_ROLE = '" + requestedRole + "': the role flag was removed. "
                    "Unset it; a primary with a standby sets --replicate-listen, a standby "
                    "--standby-of, and a node of a quorum --peers (docs/Runbook.md §10)");
        }

        workerCores = validateWorkerCores(cfg, numThreads > 0 ? numThreads : 1,
                                          Utils::allowedCpus(), vr);

        if (!vr.ok) {
            std::cerr << "[Config] FATAL: startup configuration is invalid — "
                         "refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
        std::cout << "[Config] Startup validation passed\n";
    }

    // ── Order entry settings ─────────────────────────────────────────
    // Checked here so a refusal comes before a journal is replayed. Each is the
    // flag, then the environment, then the config file (Config::getString reads
    // the same OB_ name first).
    const auto setting = [&](const char* flag, const char* key, const char* fallback) {
        const std::string fromFlag = flagOrEnv(argc, argv, flag, "");
        return fromFlag.empty() ? cfg.getString(key, fallback) : fromFlag;
    };
    const std::string gatewayBind = setting("--gateway-bind", "gateway_bind", "127.0.0.1");
    // Loopback, like the admin port: the engine speaks no TLS, so a client off
    // this host reaches the port through the sidecar in deploy/tls. Leaving
    // loopback is a waiver by name, flag or env only, like the others.
    {
        const bool plaintextAllowed =
            flagOrEnvBool(argc, argv, "--gateway-allow-plaintext", "OB_GATEWAY_ALLOW_PLAINTEXT");
        ConfigValidationResult vr;
        validateGatewayBind(gatewayBind, plaintextAllowed, vr);
        if (!vr.ok) {
            std::cerr << "[Gateway] FATAL: refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
        if (!isLoopbackIpv4(gatewayBind)) {
            std::cerr << "[Gateway] WARNING: the order port listens on " << gatewayBind
                      << " in plaintext (--gateway-allow-plaintext). Every login secret\n"
                         "          and order crosses the network unencrypted.\n";
        }
    }
    const std::string gatewayPortText = setting("--gateway-port", "gateway_port", "9001");
    uint16_t gatewayPort = 0;
    const char* const gatewayPortEnd = gatewayPortText.data() + gatewayPortText.size();
    if (const auto [end, ec] =
            std::from_chars(gatewayPortText.data(), gatewayPortEnd, gatewayPort);
        ec != std::errc{} || end != gatewayPortEnd || gatewayPortText.empty()) {
        std::cerr << "[Config] FATAL: gateway port '" << gatewayPortText
                  << "' is not a number from 0 to 65535\n";
        return 1;
    }
    // ITCH market data: off unless --itch-dest. Every value is checked here,
    // before replay, and a bad one refuses to boot naming its flag.
    ItchFeedSettings itch;
    {
        ConfigValidationResult vr;
        itch = validateItchFeed(
            {.dest = setting("--itch-dest", "itch_dest", ""),
             .destB = setting("--itch-dest-b", "itch_dest_b", ""),
             .interfaceA = setting("--itch-interface", "itch_interface", ""),
             .interfaceB = setting("--itch-interface-b", "itch_interface_b", ""),
             .session = setting("--itch-session", "itch_session", ""),
             .seqFile = setting("--itch-seq-file", "itch_seq_file", ""),
             .retransmitPort = setting("--itch-retransmit-port", "itch_retransmit_port", ""),
             .retransmitBind = setting("--itch-retransmit-bind", "itch_retransmit_bind", ""),
             .ttl = setting("--itch-ttl", "itch_ttl", ""),
             .store = setting("--itch-store", "itch_store", ""),
             .requestPort = setting("--itch-request-port", "itch_request_port", ""),
             .requestBind = setting("--itch-request-bind", "itch_request_bind", ""),
             .snapshotPort = setting("--itch-snapshot-port", "itch_snapshot_port", ""),
             .snapshotBind = setting("--itch-snapshot-bind", "itch_snapshot_bind", ""),
             .heartbeatMs = setting("--itch-heartbeat-ms", "itch_heartbeat_ms", ""),
             .replicated = !setting("--replicate-listen", "replicate_listen", "").empty() ||
                           !setting("--standby-of", "standby_of", "").empty() ||
                           !setting("--peers", "peers", "").empty()},
            journalWaived, vr);
        if (!vr.ok) {
            std::cerr << "[ITCH] FATAL: refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
    }
    // The journal's sync policy (lane pipeline).
    JournalSyncSetting journalSync = JournalSyncSetting::Group;
    {
        ConfigValidationResult vr;
        journalSync = validateJournalSync(setting("--journal-sync", "journal_sync", "group"), vr);
        if (!vr.ok) {
            std::cerr << "[Engine] FATAL: refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
    }
    // Execution reports a session missed, kept for its resume (lane dropcopy).
    const std::string reportStore = setting("--report-store", "report_store", "");
    {
        ConfigValidationResult vr;
        validateReportStore(reportStore, flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH"), vr);
        if (!vr.ok) {
            std::cerr << "[Gateway] FATAL: refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
    }
    // A warm standby (lane ops). An empty token with --admin-no-auth is what
    // leaves the admin port open; with both, the token wins.
    ReplicationSettings replicationSettings;
    {
        ConfigValidationResult vr;
        replicationSettings = validateReplication(
            {.clusterId = setting("--cluster-id", "cluster_id", ""),
             .nodeId = setting("--node-id", "node_id", ""),
             .listen = setting("--replicate-listen", "replicate_listen", ""),
             .standbyOf = setting("--standby-of", "standby_of", ""),
             .peers = setting("--peers", "peers", ""),
             .journalOnly = flagOrEnvBool(argc, argv, "--journal-only", "OB_JOURNAL_ONLY"),
             .allowPlaintext = flagOrEnvBool(argc, argv, "--replicate-allow-plaintext",
                                             "OB_REPLICATE_ALLOW_PLAINTEXT"),
             .journalWaived = flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH").empty(),
             .adminAuthDisabled = flagOrEnv(argc, argv, "--admin-token", "OB_ADMIN_TOKEN").empty() &&
                                  flagOrEnvBool(argc, argv, "--admin-no-auth", "OB_ADMIN_NO_AUTH"),
             .hasReportStore = !reportStore.empty(),
             .publishes = itch.enabled},
            vr);
        if (!vr.ok) {
            std::cerr << "[Replication] FATAL: refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
    }
    // Follows a primary: recovers like one, then takes its journal and opens no
    // feed, worker, timer, scheduler or order port until it is promoted
    // (Standby.h, docs/HighAvailability.md §5.3). A node of a quorum starts as
    // one whatever it was before: only a vote makes a primary. A witness
    // may lead too, to hand its records on; it never trades.
    const bool hasQuorum = replicationSettings.hasQuorum();
    const bool isWitness = replicationSettings.journalOnly;
    const bool isStandby = replicationSettings.isStandby() || hasQuorum;
    ParticipantAuth participantAuth;
    if (!loadParticipantAuth(setting("--participant-credentials", "participant_credentials", ""),
                             flagOrEnvBool(argc, argv, "--no-participant-auth",
                                           "OB_NO_PARTICIPANT_AUTH"),
                             participantAuth)) {
        return 1;
    }
    {
        ConfigValidationResult vr;
        validateRiskCoverage(cfg, participantAuth.participantIds(), waivers.riskLimits, vr);
        if (!vr.ok) {
            std::cerr << "[Config] FATAL: refusing to start:\n";
            for (const auto& e : vr.errors) std::cerr << "  - " << e << "\n";
            return 1;
        }
    }

    // The default per-participant rate limit, from the validated keys. At boot
    // and on SIGHUP: it used to be read only on SIGHUP, so every restart came
    // up unlimited whatever the file said (SURF-10).
    const auto applyRateLimit = [](MatchingEngine& eng, const Config& from) {
        const auto rate = static_cast<uint64_t>(from.getInt64("rate_limit.default_rate", 0));
        const auto burst = static_cast<uint64_t>(from.getInt64("rate_limit.default_burst", 0));
        if (rate == 0) return;
        eng.getRateLimiter().reconfigure(rate, burst);
        std::cout << "[Config] Rate limit: " << rate << " msg/s, burst " << burst
                  << " per participant\n";
    };

    // ── Engine ────────────────────────────────────────────────────────
    // The feeds outlive the engine and the gateway, whose event thread calls
    // them through each book's multiplexer.
    // Each book's updates reach /orderbook_md from the order port's event
    // thread, once the journal entry behind them is durable (DA-4): the
    // gateway's execution reports carry them as each book's downstream
    // listener. Nothing here reads a book (LF-2, MD-11).
    MarketDataPublisher mdPub("orderbook_md");
    std::vector<std::unique_ptr<MarketDataPublisher::MdListener>> mdListeners;
    std::unique_ptr<ItchVenueFeed> itchFeed;
    ItchFeedSettings feed;   // `itch`, in this term's session on a node that replicates
    std::vector<MultiplexListener> bookFeeds(numSymbols);
    CommitPoint commit;   // with --peers: outlives all that waits on it (QuorumGate.h)
    MatchingEngine engine;
    if (hasQuorum && !isWitness) engine.setCommitPoint(&commit);
    for (size_t s = 0; s < numSymbols; ++s) {
        engine.addSymbol(static_cast<SymbolId>(s));
    }
    // No session end until a SessionScheduler (below) brings one, so a DAY
    // order without an expiry is refused instead of resting as GTC (PRIOR-7).
    engine.setSessionEndScheduled(false);
    std::cout << "[Engine] Registered " << numSymbols << " symbols\n";

    // STP-8: a symbol trades in the band its config names, set before replay
    // so no first order can pick one (unset, a book centres its band on its
    // first rest, and one participant's 1-tick bid made every real price
    // unrestable). Validation refused a symbol without one unless
    // --no-price-band, and a band the price map cannot hold.
    size_t banded = 0;
    for (size_t s = 0; s < numSymbols; ++s) {
        const std::string key = "instrument." + std::to_string(s) + ".";
        if (!cfg.has(key + "min_price")) continue;
        engine.getOrderBook(static_cast<SymbolId>(s))
            ->setPriceRange(cfg.getInt64(key + "min_price"), cfg.getInt64(key + "max_price"));
        ++banded;
    }
    std::cout << "[Config] Price bands set for " << banded << " of " << numSymbols << " symbols"
              << (banded < numSymbols ? " (--no-price-band: the rest centre on their first rest)"
                                      : "")
              << "\n";

    // Position limits, before replay; the ledger is rebuilt from the books
    // after it. Validation refused a participant the port serves without one
    // unless --no-risk-limits.
    {
        ConfigValidationResult ignored;
        const std::vector<ParticipantId> limited = configuredParticipants(cfg, ignored);
        for (const ParticipantId id : limited) {
            engine.setPositionLimit(
                id, cfg.getInt64("participant." + std::to_string(id) + ".position_limit"));
        }
        std::cout << "[Risk] Position limits set for " << limited.size() << " participant(s)"
                  << (waivers.riskLimits ? " (--no-risk-limits: any other is unlimited)" : "")
                  << "\n";
    }

    applyRateLimit(engine, cfg);

    // Enable, refuse and replay the journal (JournalBoot.h). Group commit by
    // default: the order port answers a request only once a synced step end of
    // its worker covers it (TcpGateway, D7), so kill -9 cannot lose an acked
    // order under either policy, and requests queued together share a sync.
    const Journal::SyncPolicy syncPolicy = journalSync == JournalSyncSetting::Immediate
                                               ? Journal::SyncPolicy::Immediate
                                               : Journal::SyncPolicy::GroupCommit;
    // The report store is brought up to the journal by the same replay: a report
    // the last run released or journaled and did not store is made again, with
    // its number, before the order port opens (ReportRebuild.h).
    auto store = std::make_unique<ReportStore>();
    ReportRebuild rebuild(*store, /*following=*/isStandby);
    if (!reportStore.empty()) {
        std::string err;
        if (!store->open(reportStore, err)) {
            std::cerr << "[Gateway] FATAL: " << err << " — refusing to start.\n";
            return 1;
        }
        engine.setReplayListener(&rebuild);
    }
    if (std::string err; hasQuorum &&
        !markIfBlank(flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH"), err)) {
        std::cerr << "[Replication] FATAL: " << err << " — refusing to start.\n";
        return 1;
    }
    if (isWitness) {
        std::string err;
        if (!openWitnessJournal(engine, flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH"),
                                syncPolicy, err)) {
            std::cerr << "[Witness] FATAL: " << err << " — refusing to start.\n";
            return 1;
        }
    } else if (const int rc = bootJournal(engine, argc, argv, syncPolicy, /*follow=*/isStandby);
               rc != 0) {
        return rc;
    }
    if (!isStandby) engine.setReplayListener(nullptr);
    if (std::string err; !isStandby && !reportStore.empty() && !rebuild.finish(err)) {
        std::cerr << "[Gateway] FATAL: " << err << " — refusing to start.\n";
        return 1;
    }
    if (engine.getJournal())
        std::cout << "[Engine] Journal sync: "
                  << (journalSync == JournalSyncSetting::Immediate ? "immediate" : "group") << "\n";
    if (!engine.getJournal()) {
        std::cout << "[Engine] No journal (--no-journal). Every order the port\n"
                     "         acknowledges lives only in memory and is lost on any restart.\n";
    }

    const std::string maxSizeStr = flagOrEnv(argc, argv, "--journal-max-mb", "OB_JOURNAL_MAX_SIZE_MB");
    const size_t journalMaxMb = maxSizeStr.empty() ? 0 : std::stoul(maxSizeStr);
    // The engine's own checkpoint thread takes it (a standby: between two batches),
    // never the loop below, which must go on hearing signals and sending alerts.
    if (journalMaxMb > 0) engine.limitCheckpointBytes(journalMaxMb * 1024 * 1024);

    // ── Alerting (config-driven) ──────────────────────────────────────
    //
    // alert_webhook_url / alert_webhook_format / alert_min_level existed only
    // as commented-out lines in config/engine.conf.example. NO CODE READ THEM,
    // so AlertDispatcher — implemented and unit-tested — was reachable from no
    // production path at all. That is wired here.
    //
    // THE https LIMIT IS REPORTED AT STARTUP, NOT AT DELIVERY. AlertDispatcher
    // has no TLS client: httpPost speaks plain HTTP, so addWebhook() returns
    // false for any https:// URL. Finding that out when the first incident
    // fires is the worst possible time, and the shipped example config pointed
    // at https://hooks.slack.com/... — a URL the code provably refuses.
    //
    // The engine deliberately does NOT gain a TLS stack for this. It has no
    // external dependencies beyond liburing on Linux, and adding OpenSSL to
    // deliver one webhook would trade that for a supply-chain surface on the
    // alerting path of all places. The standard answer is a local terminator:
    // point the engine at http://127.0.0.1:<port> and let a sidecar do TLS to
    // Slack or PagerDuty. That is documented in engine.conf.example and
    // repeated in the failure message below.
    static AlertDispatcher alerts;
    // The disks are DiskWatch's here, on a standby too: not the same alert twice.
    CapacityThresholds thresholds;
    thresholds.journalDiskPct = 1.0;
    engine.getCapacityMonitor().setThresholds(thresholds);
    const std::string alertUrl = cfg.getString("alert_webhook_url", "");
    if (!alertUrl.empty()) {
        const std::string fmtStr = cfg.getString("alert_webhook_format", "generic");
        AlertDispatcher::Format fmt = AlertDispatcher::Format::Generic;
        if (fmtStr == "slack")          fmt = AlertDispatcher::Format::Slack;
        else if (fmtStr == "pagerduty") fmt = AlertDispatcher::Format::PagerDuty;
        else if (fmtStr != "generic") {
            std::cerr << "[Alert] FATAL: unknown alert_webhook_format '" << fmtStr
                      << "' — expected generic, slack or pagerduty.\n";
            return 1;
        }

        const std::string lvlStr = cfg.getString("alert_min_level", "warning");
        AlertLevel minLevel = AlertLevel::Warning;
        if (lvlStr == "info")          minLevel = AlertLevel::Info;
        else if (lvlStr == "critical") minLevel = AlertLevel::Critical;
        else if (lvlStr == "fatal")    minLevel = AlertLevel::Fatal;
        else if (lvlStr != "warning") {
            std::cerr << "[Alert] FATAL: unknown alert_min_level '" << lvlStr
                      << "' — expected info, warning, critical or fatal.\n";
            return 1;
        }

        if (!alerts.addWebhook(alertUrl, fmt, cfg.getString("alert_routing_key", ""),
                               minLevel)) {
            std::cerr
                << "[Alert] FATAL: cannot deliver to " << alertUrl << "\n"
                << "        AlertDispatcher has no TLS client, so an https://\n"
                << "        endpoint is undeliverable. Refusing to start rather\n"
                << "        than run with alerting that silently drops every\n"
                << "        alert — you would find out during the incident it\n"
                << "        was supposed to announce.\n"
                << "        Run a local TLS terminator and point this at it:\n"
                << "          alert_webhook_url = http://127.0.0.1:8081/alerts\n"
                << "        (the sidecar forwards to Slack/PagerDuty over TLS)\n";
            return 1;
        }
        alerts.start();
        engine.getCapacityMonitor().setAlertDispatcher(&alerts);
        engine.getKillSwitch().setAlertDispatcher(&alerts);
        std::cout << "[Alert] Webhook enabled: " << alertUrl
                  << " (format=" << fmtStr << ", min_level=" << lvlStr << ")\n";
    }

    // Session timetable (roadmap 1.8-H8). Off unless asked for: the hours,
    // the timezone, the calendar and what a late start does are venue
    // decisions this binary does not make on its own. Parsed before the
    // engine starts so a bad value refuses to boot rather than running
    // without a close.
    // The flag, then OB_SESSION_SCHEDULE, then `session_schedule` in the
    // config file (Config::getString reads that same env name first).
    std::string sessionSpec =
        flagOrEnv(argc, argv, "--session-schedule", "OB_SESSION_SCHEDULE");
    if (sessionSpec.empty()) sessionSpec = cfg.getString("session_schedule");
    std::optional<SessionSchedule> sessionSchedule;
    if (!sessionSpec.empty()) {
        sessionSchedule = parseSessionSchedule(sessionSpec);
        if (!sessionSchedule) {
            std::cerr << "FATAL: --session-schedule / session_schedule '" << sessionSpec
                      << "' is not HH:MM,HH:MM,HH:MM,HH:MM (pre-open, open, closing"
                         " auction, close; UTC, strictly increasing)\n";
            return 1;
        }
    }

    // The primary's end of replication. Declared after the engine, whose
    // journal its shipper reads.
    ReplicationNode replication;
    replication.configure(replicationSettings,
                          matchingSettings(cfg, numSymbols, sessionSpec, participantAuth), engine);

    // ── What a primary runs and a standby does not ────────────────────
    // A primary opens these here, in this order. A standby opens them at its
    // promotion, on the admin server's thread, with the replay behind it. Each
    // is opened once, so a promotion asked for again after one of them failed
    // goes on from there; `err` and `part` say which that was.
    TcpGateway gateway(engine);
    // On a return after the workers started (a port that is taken): they call
    // into the gateway, so they stop before it goes. After a clean shutdown
    // this does nothing. The scheduler, below, goes first.
    struct StopsWorkers {
        TcpGateway& gateway;
        MatchingEngine& engine;
        ~StopsWorkers() {
            stopOrderPortOrExit(gateway);
            engine.stopAsync();
        }
    } stopsWorkers{gateway, engine};
    std::unique_ptr<SessionScheduler> scheduler;
    bool shmFeed = false, feedsOpen = false, reportsOpen = false, workersOn = false;
    const char* part = "";
    // Set last: the main loop looks at the feed and the shipper only after it.
    std::atomic<bool> serving{false};

    const auto openFeeds = [&](std::string& err) {
        // After replay, so replayed orders are not republished, and before the workers
        // start, because they read the listener slot unlocked.
        if (shmFeed = mdPub.start(); shmFeed) {
            std::cout << "[MarketData] Publishing to shared memory /orderbook_md\n";
        } else {
            std::cerr << "[MarketData] WARNING: could not open /orderbook_md; no feed\n";
        }

        // ITCH: the replayed books go out as the start of day, cut here while no
        // worker runs, so every later event follows them. From now on every feed
        // call is on the gateway's event thread (pumpReports, TcpGateway.cpp);
        // main hands the publisher over before that thread starts.
        if (itch.enabled) {
            feed = itch;
            if (replicationSettings.enabled() &&
                !itchFeedOfTerm(feed, engine.getJournal()->term(), err)) {
                part = "ITCH";
                mdPub.stop();
                return false;
            }
            // Named, so a field added to the config can never take another's value.
            itchFeed = std::make_unique<ItchVenueFeed>(ItchVenueFeedConfig{
                .session = feed.session,
                .destIp = feed.destIp,
                .destPort = feed.destPort,
                .ttl = feed.ttl,
                .interfaceIp = feed.interfaceA,
                .destIpB = feed.destIpB,
                .destPortB = feed.destPortB,
                .interfaceIpB = feed.interfaceB,
                .seqFile = feed.seqFile,
                .seqReserveBlock = 65536,
                .retransmitCapacity = size_t{1} << 16,
                .retransmit = feed.retransmitPort != 0,
                .retransmitBind = feed.retransmitBind,
                .retransmitPort = feed.retransmitPort,
                .retransmitStoreFile = feed.storeFile,
                .snapshot = feed.snapshotPort != 0,
                .snapshotBind = feed.snapshotBind,
                .snapshotPort = feed.snapshotPort,
                .moldRequest = feed.requestPort != 0,
                .moldRequestBind = feed.requestBind,
                .moldRequestPort = feed.requestPort,
                .heartbeatIntervalNs = uint64_t{feed.heartbeatMs} * 1'000'000});
            std::vector<BookSnapshotEvent> startOfDay;
            try {
                for (size_t s = 0; s < numSymbols; ++s) {
                    OrderBook& book = *engine.getOrderBook(static_cast<SymbolId>(s));
                    itchFeed->addBook(book);
                    startOfDay.push_back(book.displayedSnapshot());
                }
            } catch (const std::exception& e) {
                err = e.what();
            }
            if (!err.empty() || !itchFeed->start(err) || !itchFeed->publishStartOfDay(startOfDay, err)) {
                part = "ITCH";
                itchFeed.reset();
                mdPub.stop();   // both again at the next call
                return false;
            }
            std::cout << "[ITCH] Publishing ITCH 5.0 over MoldUDP64 to " << feed.destIp << ":"
                      << feed.destPort
                      << (feed.destIpB.empty() ? "" : " and " + feed.destIpB + ":" +
                                                      std::to_string(feed.destPortB))
                      << ", session " << feed.session << ", start of day sent ("
                      << itchFeed->messagesSent() << " messages, next sequence "
                      << itchFeed->nextSequence() << ")";
            if (itchFeed->retransmitPort() != 0)
                std::cout << "; retransmission on " << feed.retransmitBind << ":"
                          << itchFeed->retransmitPort();
            if (const MoldRequestServer* r = itchFeed->moldRequestServer())
                std::cout << "; UDP re-request on " << feed.requestBind << ":" << r->boundPort();
            if (itchFeed->snapshotPort() != 0)
                std::cout << "; snapshots on " << feed.snapshotBind << ":" << itchFeed->snapshotPort();
            std::cout << "; "
                      << (feed.storeFile.empty() ? "re-requests served from memory only"
                                                 : "re-requests served from the store " + feed.storeFile)
                      << "; "
                      << (feed.heartbeatMs == 0 ? std::string("no heartbeats")
                                                : "heartbeat every " + std::to_string(feed.heartbeatMs) +
                                                      " ms idle")
                      << "\n";
            itchFeed->releasePublishThread();
        }
        for (size_t s = 0; s < numSymbols; ++s) {
            if (shmFeed) {
                mdListeners.push_back(mdPub.createListener(static_cast<SymbolId>(s)));
                bookFeeds[s].add(mdListeners.back().get());
            }
            if (itchFeed) bookFeeds[s].add(&itchFeed->listener(static_cast<SymbolId>(s)));
            if (shmFeed || itchFeed)
                engine.getOrderBook(static_cast<SymbolId>(s))->setEventListener(&bookFeeds[s]);
        }
        return true;
    };
    const auto openReports = [&](std::string& err) {
        // Execution reports, and the market-data feed behind them, go out only
        // once the journal holds what produced them. Installed on the books and
        // the workers, so before they start.
        gateway.enableExecutionReports();
        if (!reportStore.empty()) {
            if (!store || !gateway.adoptReportStore(std::move(store), err)) {
                part = "Gateway";
                if (err.empty()) err = "the report store was refused; restart this node";
                return false;
            }
            std::cout << "[Gateway] Report store " << reportStore << ": " << gateway.reportsStored()
                      << " reports held";
            if (rebuild.added() != 0)
                std::cout << ", " << rebuild.added() << " of them made again from the journal";
            std::cout << "; a session resumes from it"
                      << (participantAuth.enabled()
                              ? ""
                              : " (not with --no-participant-auth: resume needs credentials)")
                      << "\n";
        }
        // The ITCH feed fills datagrams; each pass of the event loop sends what it
        // holds (ItchVenueFeed::tick), so no message waits longer than one pass.
        if (ItchVenueFeed* f = itchFeed.get()) {
            gateway.setTickHandler([f] { f->tick(); });
            gateway.setLoopEndHandler([f] { f->releasePublishThread(); });
        }
        return true;
    };
    const auto startWorkers = [&] {
        std::cout << "[Engine] Starting async mode with " << numThreads << " worker threads...\n";
        engine.setWorkerCores(workerCores);
        engine.startAsync(numThreads, 8192);
        // GTD/DAY expiry. Nothing started this, so GTD orders rested and traded
        // forever. Safe in async mode: each sweep is posted to every worker as an
        // in-band control message, never run against a book from this thread.
        engine.startExpiryTimer();

        if (sessionSchedule) {
            std::vector<SymbolId> universe;
            for (size_t s = 0; s < numSymbols; ++s) universe.push_back(static_cast<SymbolId>(s));
            scheduler = std::make_unique<SessionScheduler>(engine, std::move(universe),
                                                           *sessionSchedule);
#ifdef OB_TEST_FIXED_SESSION_CLOCK
            // Only the test executable OrderEngineFixedClock is compiled with
            // this (tests/CMakeLists.txt): noon on a Wednesday, whatever day
            // the test runs. No flag or variable of OrderEngine moves the clock.
            scheduler->setClock([] { return uint64_t{12} * 3600 * 1000; });
            scheduler->setTradingDateFn([] { return uint32_t{19998}; });
            std::cerr << "[Session] TEST BUILD, NOT FOR TRADING: the session clock is fixed "
                         "at 2024-10-02 12:00 UTC\n";
#endif
            scheduler->start();
            std::cout << "[Session] Scheduler on: " << sessionSpec
                      << " UTC, Monday to Friday (pre-open, open, closing auction, close)\n";
        }
    };
    const auto startTrading = [&](std::string& err) {
        if (!feedsOpen && !(feedsOpen = openFeeds(err))) return false;
        if (!reportsOpen && !(reportsOpen = openReports(err))) return false;
        if (!workersOn) startWorkers();
        workersOn = true;
        part = "Replication";
        return replication.startShipping(engine, err);
    };
    if (std::string err; !isStandby && !startTrading(err)) {
        std::cerr << "[" << part << "] FATAL: " << err << " — refusing to start.\n";
        return 1;
    }

    // Declared before the admin server, which promotes, and in this order: the
    // receiver hands records to the standby, and a quorum's node to its sink.
    std::optional<Standby> standby;
    std::optional<ReplicationReceiver> receiver;
    std::optional<JournalOnlySink> witness;
    // On every way out: its threads call into the sink, and into the gateway.
    struct StopsFirst {
        ReplicationNode& node;
        ~StopsFirst() { node.stopShipping(); }
    } stopsFirst{replication};

    // ── Admin HTTP server ────────────────────────────────────────────
    AdminServer admin(engine, adminPort);
    const std::string promotionLog =
        flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH") + ".promotions";
    if (hasQuorum) {
        admin.setReplication({[&] { return replication.identity(); },
                              [&] {
                                  return isWitness ? replication.quorum()->status()
                                                   : standby->status();
                              },
                              [&](uint64_t& term, std::string& err) {
                                  return isWitness ? replication.quorum()->requestPromotion(term, err)
                                                   : standby->promote(term, err);
                              },
                              promotionLog, /*quorum=*/true});
        showQuorum(admin, gateway, commit);
    } else if (isStandby)
        admin.setReplication({[&] { return replication.identity(); },
                              [&] {   // this thread promotes, so it sees the shipper whole
                                  return standby->promoted() && replication.shipper()
                                             ? replication.shipper()->status()
                                             : standby->status();
                              },
                              [&](uint64_t& term, std::string& err) {
                                  return standby->promote(term, err);
                              },
                              promotionLog});
    else if (replication.shipper())
        admin.setReplication(replication.primaryControl(promotionLog));
    // What the order port lost on the way to the feeds, and the ITCH feed's
    // own state: a halted feed sends nothing until a restart.
    // What an operator halted or blocked (POST /controls), so an alert can say
    // it still is: only the operator releases it.
    admin.addMetric("controlsAllHalted", [&engine]() -> uint64_t {
        return engine.getKillSwitch().isGloballyHalted();
    });
    admin.addMetric("controlsHaltedSymbols", [&engine]() -> uint64_t {
        return engine.getKillSwitch().persistentState().haltedSymbols.size();
    });
    admin.addMetric("controlsBlockedParticipants", [&engine]() -> uint64_t {
        return engine.getKillSwitch().persistentState().throttles.size();
    });
    // What is left on each disk the engine writes to; a full one halts the
    // journal, so all trading, until a restart (Runbook §7).
    const std::string journalFile = flagOrEnv(argc, argv, "--journal", "OB_JOURNAL_PATH");
    const auto diskMetric = [&admin](const char* name, const std::string& file) {
        if (!file.empty())
            admin.addMetric(name, [file]() -> uint64_t { return diskSpaceOf(file).available; });
    };
    diskMetric("journalDiskFreeBytes", journalFile);
    diskMetric("reportStoreDiskFreeBytes", reportStore);
    diskMetric("itchStoreDiskFreeBytes", itch.storeFile);
    DiskWatch disks({journalFile, reportStore, itch.storeFile});
    admin.addMetric("gatewayReportsDropped", [&gateway] { return gateway.reportsDropped(); });
    // Never shown: the journal or the report store refused what is behind them.
    admin.addMetric("gatewayReportsWithheld", [&gateway] { return gateway.reportsWithheld(); });
    // No session to hear them; lost unless --report-store holds them for a resume.
    admin.addMetric("gatewayReportsUndelivered",
                    [&gateway] { return gateway.reportsUndelivered(); });
    admin.addMetric("gatewaySnapshotsQueued", [&gateway] { return gateway.snapshotsQueued(); });
    admin.addMetric("gatewayBooksAwaitingResync",
                    [&gateway] { return gateway.booksAwaitingResync(); });
    // Report streams (lane dropcopy); 0 without --report-store. Failed: 1 once
    // the store stopped taking reports (disk full); Runbook §4.
    if (queuedLog) admin.addMetric("logLinesDropped", [queuedLog] { return queuedLog->dropped(); });
    admin.addMetric("gatewayReportsStored", [&gateway] { return gateway.reportsStored(); });
    admin.addMetric("gatewayReportStoreBytes", [&gateway] { return gateway.reportStoreBytes(); });
    admin.addMetric("gatewayReportStoreFailed",
                    [&gateway] { return uint64_t{gateway.reportStoreFailed()}; });
    admin.addMetric("gatewayResumesServed", [&gateway] { return gateway.resumesServed(); });
    admin.addMetric("gatewayReportsReplayed", [&gateway] { return gateway.reportsReplayed(); });
    admin.addMetric("gatewayDropCopySessions", [&gateway] { return gateway.dropCopySessions(); });
    if (itch.enabled) {   // 0 on a standby, whose feed opens at its promotion
        const auto feedMetric = [&](const char* name, uint64_t (*read)(ItchVenueFeed&)) {
            admin.addMetric(name, [&itchFeed, read] { return itchFeed ? read(*itchFeed) : 0; });
        };
        using Feed = ItchVenueFeed&;
        feedMetric("itchMessagesSent", [](Feed f) -> uint64_t { return f.messagesSent(); });
        feedMetric("itchDatagramsSent", [](Feed f) -> uint64_t { return f.datagramsSent(); });
        feedMetric("itchSendFailures", [](Feed f) -> uint64_t { return f.sendFailures(); });
        if (!itch.destIpB.empty()) {
            feedMetric("itchDatagramsSentB", [](Feed f) -> uint64_t { return f.datagramsSentB(); });
            feedMetric("itchSendFailuresB", [](Feed f) -> uint64_t { return f.sendFailuresB(); });
        }
        feedMetric("itchResyncs", [](Feed f) -> uint64_t { return f.resyncs(); });
        feedMetric("itchSeqPersists", [](Feed f) -> uint64_t { return f.seqPersists(); });
        feedMetric("itchHalted", [](Feed f) -> uint64_t { return f.halted(); });
        feedMetric("itchHeartbeatsSent", [](Feed f) -> uint64_t { return f.heartbeatsSent(); });
        if (!itch.storeFile.empty())   // 1: the store stopped appending (disk full); Rule 13.7
            feedMetric("itchStoreFailed", [](Feed f) -> uint64_t { return f.journal().storeFailed(); });
        if (itch.snapshotPort != 0)
            feedMetric("itchSnapshotsServed", [](Feed f) -> uint64_t { return f.snapshotsServed(); });
        if (itch.requestPort != 0) {
            feedMetric("itchRequestsServed",
                       [](Feed f) -> uint64_t { return f.moldRequestServer()->requestsServed(); });
            feedMetric("itchRequestsIgnored",
                       [](Feed f) -> uint64_t { return f.moldRequestServer()->requestsIgnored(); });
            feedMetric("itchRequestsThrottled",
                       [](Feed f) -> uint64_t { return f.moldRequestServer()->requestsThrottled(); });
            feedMetric("itchRequestMessagesResent",
                       [](Feed f) -> uint64_t { return f.moldRequestServer()->messagesResent(); });
            feedMetric("itchRequestSendFailures",
                       [](Feed f) -> uint64_t { return f.moldRequestServer()->sendFailures(); });
        }
    }
    // Loopback unless widened: the port is plain HTTP. A bad address makes
    // admin.start() below refuse.
    if (const std::string adminBind = flagOrEnv(argc, argv, "--admin-bind", "OB_ADMIN_BIND");
        !adminBind.empty()) {
        admin.setBindAddress(adminBind);
    }
    const std::string adminToken = flagOrEnv(argc, argv, "--admin-token", "OB_ADMIN_TOKEN");
    // Presence is enough. Read as a value-taking flag, a bare --admin-no-auth
    // in the last argv slot was invisible, so the opt-out the FATAL message
    // below tells operators to pass did nothing.
    const bool adminAuthDisabled =
        flagOrEnvBool(argc, argv, "--admin-no-auth", "OB_ADMIN_NO_AUTH");

    if (!adminToken.empty()) {
        admin.setAdminToken(adminToken);
        std::cout << "[Admin] Token auth enabled on all endpoints (except /health)\n";
    } else if (adminAuthDisabled) {
        admin.setAuthDisabled(true);
        std::cout << "[Admin] Auth explicitly disabled via --admin-no-auth\n";
    } else {
        // Refuse to boot rather than serve the book and risk state openly
        // because a token was omitted. Opting out is available, but has to
        // be deliberate.
        std::cerr << "[Admin] FATAL: no admin token configured.\n"
                  << "        Set --admin-token / OB_ADMIN_TOKEN, or pass\n"
                  << "        --admin-no-auth (OB_ADMIN_NO_AUTH=1) to run the admin\n"
                  << "        port unauthenticated on purpose.\n";
        return 1;
    }
    // ── Order entry ──────────────────────────────────────────────────
    // After replay, so no order races the book being rebuilt, and before Ready.
    const auto openOrderPort = [&](std::string& err) {
        gateway.setBindAddress(gatewayBind);
        gateway.setParticipantAuth(participantAuth.enabled() ? &participantAuth : nullptr);
        if (replicationSettings.enabled()) gateway.setTerm(engine.getJournal()->term());
        if (!gateway.start(gatewayPort)) {
            err = "Failed to start gateway on " + gatewayBind + ":" + std::to_string(gatewayPort);
            return false;
        }
        std::cout << "[Gateway] Order Gateway listening on " << gatewayBind << ":" << gateway.port()
                  << std::endl;

        // ── Ready ────────────────────────────────────────────────────────
        // A "warmup" used to run here: 200 Limit orders per symbol — 800 at the
        // default --symbols 4 — attributed to participants 1 and 2 and submitted
        // through processOrder before the engine announced itself. They were not a
        // warmup. They rested in the live book and were served on /book, so a
        // client's first fill was against a counterparty that had never submitted
        // anything; they consumed client order ids 1..200*symbols, so a client
        // numbering from 1 collided with DuplicateOrderId; and they were journaled,
        // so the WAL opened with fabricated state. The log said "Warming up books",
        // which reads as page-faulting, and then "System ready".
        //
        // Nothing replaces it. If pre-faulting the pools is ever worth doing,
        // MemoryPool::warmup (include/MemoryPool.h:89) touches the memory without
        // inventing orders — the book is the wrong place for a page-fault workaround.
        admin.setReady(true);
        std::cout << "[Engine] Ready for traffic.\n";

        std::cout << "═══════════════════════════════════════════════════\n";
        std::cout << "  Order entry:   port " << gateway.port() << "\n";
        std::cout << "  Admin server:  http://localhost:" << adminPort << "\n";
        std::cout << "  Endpoints:\n";
        std::cout << "    GET /metrics              — throughput & queue depth\n";
        std::cout << "    GET /otr?participantId=X  — order-to-trade ratio\n";
        std::cout << "    GET /book?symbolId=Y      — L2 order book snapshot\n";
        std::cout << "═══════════════════════════════════════════════════\n";
        std::cout << "Press Ctrl-C to shut down.\n\n";
        serving.store(true, std::memory_order_release);
        return true;
    };

    if (hasQuorum) {
        std::string err;
        const auto follow = [&] {
            if (isWitness)
                return replication.joinQuorum(engine, witness.emplace(*engine.getJournal()), commit, "", err);
            standby.emplace(engine, &rebuild);
            return standby->start({.stopLink = [&] { replication.stopShipping(); },
                                   .linkStatus = [&] { return replication.quorum()->status(); },
                                   .open = [&](std::string& why) {
                                       return startTrading(why) && openOrderPort(why);
                                   },
                                   .vote = requestPromotion},
                                  err) &&
                   replication.joinQuorum(engine, *standby, commit, reportStore, err);
        };
        if (!follow()) {
            std::cerr << "[Replication] FATAL: " << err << " — refusing to start.\n";
            return 1;
        }
        std::cout << "[Replication] " << (isWitness ? "Witness" : "Replica") << " in a quorum of "
                  << replicationSettings.peers.size() + 1 << ", on " << replicationSettings.listenIp
                  << ":" << replication.quorum()->boundPort() << ", in term "
                  << replication.quorum()->status().term << " with "
                  << engine.getJournal()->lastIndex() << " records. "
                  << (isWitness ? "It votes and keeps the journal, and never trades"
                                : "No order port, timer or session schedule until POST /promote")
                  << "\n              (docs/Runbook.md §10).\n";
    } else if (isStandby) {
        standby.emplace(engine, reportStore.empty() ? nullptr : &rebuild);
        receiver.emplace(*standby, replication.identity(),
                         ReplicationReceiverOptions{.host = replicationSettings.primaryIp,
                                                    .port = replicationSettings.primaryPort});
        std::string err;
        const uint64_t from = engine.getJournal()->lastIndex();   // before the link writes to it
        if (!standby->start({[&] { receiver->stop(); }, [&] { return receiver->status(); },
                             [&](std::string& why) {
                                 return startTrading(why) && openOrderPort(why);
                             }},
                            err) ||
            !receiver->start(err)) {
            std::cerr << "[Standby] FATAL: " << err << " — refusing to start.\n";
            return 1;
        }
        std::cout << "[Standby] Following " << replicationSettings.primaryIp << ":"
                  << replicationSettings.primaryPort << " in term " << standby->term()
                  << " from record " << from
                  << ". No order port, timer or session schedule until POST /promote\n"
                     "          (docs/Runbook.md §10).\n";
    }
    // A failed bind used to be a line on stderr and nothing more: the engine
    // went on to announce "Ready for traffic" with no admin port, so the k8s
    // liveness probe hit nothing and the pod looked dead for an unrelated
    // reason. Refuse to come up instead.
    if (!admin.start()) {
        std::cerr << "[Admin] FATAL: admin server failed to start on port "
                  << adminPort << ".\n";
        return 1;
    }

    if (std::string err; !isStandby && !openOrderPort(err)) {
        std::cerr << "[Gateway] FATAL: " << err << "\n";
        return 1;
    }

    // What stops trading, the feed or the safety copy, and stays so until
    // somebody acts. Each has its own line on stderr too.
    constexpr std::chrono::seconds kLinkGrace{10};   // a link that dropped is mostly back sooner
    FailureWatch failures;
    bool journalThere = true;
    failures.add(AlertLevel::Fatal, "Journal", [&]() -> std::string {
        const Journal* j = engine.getJournal();
        if (j && j->halted())
            return "HALTED: a write failed. No order is taken until a restart (docs/Runbook.md §7)";
        // The next commit halts on it, but an idle engine has none. A standby
        // may be putting the primary's file in place of its own: there, only
        // that no file is there.
        if (serving.load(std::memory_order_acquire)) {
            journalThere = engine.journalFileIsThere().value_or(journalThere);
        } else {
            struct stat st {};
            journalThere = !j || journalFile.empty() || ::stat(journalFile.c_str(), &st) == 0 ||
                           errno != ENOENT;
        }
        return journalThere ? "" : "its file is GONE (removed or replaced): the next order halts "
                                   "it. Do not stop the engine; put the file back first "
                                   "(docs/Runbook.md §7)";
    });
    failures.add(AlertLevel::Fatal, "ReportStore", [&]() -> std::string {
        if (!serving.load(std::memory_order_acquire)) return "";   // a promotion may be opening it
        return !gateway.checkReportStoreFile() ? "FAILED: a write failed, or its file was removed. No "
                                             "order is taken until a restart; read docs/Runbook.md "
                                             "§8 first" : "";
    });
    failures.add(AlertLevel::Critical, "MarketData", [&]() -> std::string {
        if (!serving.load(std::memory_order_acquire) || !itchFeed) return "";
        if (itchFeed->halted())
            return "HALTED: the ITCH feed sends nothing until a restart; orders still trade "
                   "(docs/Runbook.md §8)";
        return itchFeed->journal().storeFailed()
                   ? "the ITCH store stopped: older messages cannot be re-requested "
                     "(docs/Runbook.md §8)" : "";
    });
    failures.add(AlertLevel::Fatal, "Replication", [&]() -> std::string {
        if (!serving.load(std::memory_order_acquire))
            return standby && !standby->status().connected
                       ? "this standby has no primary. If the primary is dead, nobody trades until "
                         "a node is promoted (docs/Runbook.md §10)" : "";
        if (!replication.shipper()) return "";
        return replication.shipper()->status().higherTermSeen
                   ? "DEPOSED: another node was promoted. Stop this process (docs/Runbook.md §10)" : "";
    }, kLinkGrace);
    failures.add(AlertLevel::Critical, "Standby", [&]() -> std::string {
        if (!serving.load(std::memory_order_acquire)) return "";
        if (replication.shipper())
            return replication.shipper()->status().connected
                       ? "" : "no standby is connected: this primary is the only copy";
        if (!hasQuorum || !standby) return "";
        std::string away;
        for (const auto& p : standby->status().peers)
            if (!p.connected) away += (away.empty() ? "" : ", ") + p.nodeId;
        return away.empty() ? "" : "not connected: " + away +
                                       ". Without either of them no order is acknowledged";
    }, kLinkGrace);

    FailureWatch stalls;
    watchStalls(stalls, engine, gateway, numThreads > 0 ? numThreads : 1,
                [&] { return serving.load(std::memory_order_acquire); });

    // Block until SIGINT/SIGTERM
    bool itchHaltReported = false;
    bool deposedReported = false;
    while (g_running.load(std::memory_order_acquire)) {
        exitIfDeposed(commit);
        if (standby) standby->stopLinkIfFaulted();
        const bool isServing = serving.load(std::memory_order_acquire);
        disks.check([](const std::string& file, uint64_t left, uint64_t capacity) {
            const std::string what = "the disk of " + file + " has " + std::to_string(left >> 20) +
                                     " MiB free of " + std::to_string(capacity >> 20);
            std::cerr << "[Disk] LOW: " << what << ". Full, it stops trading: free space now "
                         "(docs/Runbook.md §7).\n";
            obSink().log(obEvent("disk_low", LogSeverity::Warn)
                             .kv("file", file)
                             .kv("free_bytes", static_cast<unsigned long long>(left))
                             .kv("capacity_bytes", static_cast<unsigned long long>(capacity)));
            alerts.fire(AlertLevel::Critical, "Disk", what);
        });
        failures.check([](AlertLevel level, const std::string& source, const std::string& what) {
            alerts.fire(level, source, what);
        });
        stalls.check([](AlertLevel level, const std::string& source, const std::string& what) {
            std::cerr << "[" << source << "] STALLED: " << what << "\n";
            obSink().log(obEvent("stalled", LogSeverity::Error).kv("source", source).kv("what", what));
            alerts.fire(level, source, "STALLED: " + what);
        });
        // A feed whose sequence reservation could not be made durable sends
        // nothing more until a restart. Say so where an operator looks.
        if (isServing && itchFeed && !itchHaltReported && itchFeed->halted()) {
            itchHaltReported = true;
            std::cerr << "[ITCH] HALTED: the sequence file " << feed.seqFile
                      << " could not be written. The ITCH feed sends nothing until\n"
                         "        OrderEngine restarts; orders still trade. Fix the file's\n"
                         "        directory and restart (docs/Runbook.md §8).\n";
        }
        // Only the operator can stop it in phase 1; every order it takes from
        // here on is on a book nobody will keep.
        if (isServing && !deposedReported && replication.shipper() &&
            replication.shipper()->status().higherTermSeen) {
            deposedReported = true;
            std::cerr << "[Replication] DEPOSED: another node was promoted to a higher term. STOP "
                         "THIS PROCESS: its\n"
                         "              orders and acknowledgements are not on the new primary "
                         "(docs/Runbook.md §10).\n";
        }
        if (g_reload_config.exchange(false, std::memory_order_acq_rel) && !configPath.empty()) {
            std::cout << "[Config] SIGHUP received — reloading " << configPath << "\n";
            // A file that fails to load, or a bad rate, leaves the running limit.
            ConfigValidationResult vr;
            Config next;
            std::string err;
            // The schedule the file asks for, unless the flag decides it.
            const auto nextSchedule = [&] {
                const std::string flag = flagOrEnv(argc, argv, "--session-schedule",
                                                   "OB_SESSION_SCHEDULE");
                return flag.empty() ? next.getString("session_schedule") : flag;
            };
            if (!next.loadFile(configPath)) {
                std::cerr << "[Config] ERROR: could not reload " << configPath
                          << "; nothing changed\n";
            } else if (validateRateLimit(next, vr); !vr.ok) {
                std::cerr << "[Config] ERROR: " << vr.errors.front() << "; rate limit unchanged\n";
            } else if (!replication.acceptReload(
                           matchingSettings(next, numSymbols, nextSchedule(), participantAuth),
                           /*isStandby=*/isStandby && !isServing, err)) {
                std::cerr << "[Config] ERROR: reload refused, nothing changed: " << err << "\n";
            } else {
                applyRateLimit(engine, next);
                std::cout << "[Config] Reload applied\n";
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // Graceful shutdown (P3-6): stop admitting new orders, drain in-flight
    // requests, and checkpoint every resting order so a restart restores it.
    // DAY orders included: a SIGTERM is a deploy, a reload or a crash-restart,
    // not the end of a session, and this used to cancel every client's DAY
    // orders on each one. Nothing here knows when a session ends, so nothing
    // here cancels them.
    exitIfDeposed(commit);
    std::cout << "\n[Engine] Shutting down — draining queues...\n";
    // Waits out a promotion, and no other can begin. One that never got its
    // workers has nothing to drain and writes nothing: its journal is the
    // primary's, record for record.
    if (standby) standby->close();
    if (!workersOn) {
        admin.stop();
        replication.stopShipping();
        std::cout << (isWitness ? "[Witness]" : "[Standby]") << " Stopped at record "
                  << engine.getJournal()->lastIndex() << " of term " << engine.getJournal()->term()
                  << ". Shutdown complete.\n";
        return 0;
    }
    stopOrderPortOrExit(gateway);
    const ShutdownDeadline deadline;   // on all that follows
    // The gateway's event thread is joined: main publishes the end of messages.
    // Events still queued in the gateway are not sent; the next start of day
    // resyncs every symbol.
    if (itchFeed) {
        itchFeed->releasePublishThread();
        itchFeed->publishSystemEvent(ITCH_SE_END_OF_MESSAGES);
    }
    admin.stop();
    if (scheduler) scheduler->stop();  // no session transition during the drain
    const auto shutdownReport = engine.gracefulShutdown();
    stopOrderPortOrExit(gateway);   // its checkpoint asked the store for a sync that hung
    std::cout << "[Engine] Queues drained. DAY orders cancelled: "
              << shutdownReport.dayOrdersCancelled
              << ", persisted for restore: " << shutdownReport.ordersPersisted
              << " (GTD=" << shutdownReport.gtdOrdersPersisted
              << ", other=" << shutdownReport.otherOrdersPersisted << ")"
              << (shutdownReport.journalEnabled ? "" : " [no journal — not durable]")
              << "\n";
    engine.stopAsync();
    replication.stopShipping();
    if (itchFeed) itchFeed->stop();  // records the exact next sequence
    mdPub.stop();
    std::cout << "[Engine] Shutdown complete.\n";

    return 0;
}
