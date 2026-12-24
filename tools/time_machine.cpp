// TimeMachine — regulatory audit / postmortem replay tool.
//
// Replays a journal WAL file entry-by-entry and prints the L2 order book
// state at a given point in time (--to) or at end-of-journal.
//
// TIMESTAMP DOMAIN. Journal timestamps are NOT Unix time. Journal::now() uses
// steady_clock deliberately — a monotonic clock that NTP cannot step backwards,
// because non-monotonic timestamps would break audit replay. Its epoch is
// arbitrary (boot, on most platforms) and differs between runs of the writing
// process.
//
// This tool used to advertise `--to <unix-ns>` and compare it against those
// timestamps directly. No Unix timestamp is ever meaningfully comparable to a
// since-boot count: a present-day value (~1.7e18) exceeds every entry, so the
// tool replayed the whole journal and silently reported a cutoff it had not
// applied. --to is therefore an OFFSET from the first entry in the file, which
// is the only anchor the format actually provides.
//
// Usage:
//   ./bin/TimeMachine --journal /path/to/journal.wal [--to <ns-after-first-entry>] [--depth 5]

#include "MatchingEngine.h"
#include "Journal.h"
#include "Types.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <unistd.h>

using namespace OrderMatcher;

static void usage(const char* prog) {
    std::fprintf(stderr,
        "Usage: %s --journal <file> [--to <ns-after-first-entry>] [--depth <N>]\n"
        "\n"
        "  --journal FILE   path to the journal WAL file (required)\n"
        "  --to NS          stop this many nanoseconds after the FIRST entry's\n"
        "                   timestamp. Journal timestamps are steady_clock since\n"
        "                   boot, not Unix time, so an absolute wall-clock value\n"
        "                   is not comparable to them (default: whole journal)\n"
        "  --depth N        price levels to show on each side (default: 5)\n",
        prog);
}

int main(int argc, char* argv[]) {
    std::string journalPath;
    uint64_t stopOffsetNs  = UINT64_MAX;  // default: replay everything
    size_t   depth         = 5;

    // ── Argument parsing ──────────────────────────────────────────────────────
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--journal") == 0 && i + 1 < argc) {
            journalPath = argv[++i];
        } else if (std::strcmp(argv[i], "--to") == 0 && i + 1 < argc) {
            stopOffsetNs = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--depth") == 0 && i + 1 < argc) {
            depth = static_cast<size_t>(std::strtoull(argv[++i], nullptr, 10));
            if (depth == 0) depth = 1;
        } else if (std::strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }

    if (journalPath.empty()) {
        std::fprintf(stderr, "Error: --journal <file> is required\n");
        usage(argv[0]);
        return 1;
    }

    // The Journal would create a file that is not there.
    if (::access(journalPath.c_str(), R_OK) != 0) {
        std::fprintf(stderr, "Error: %s: %s\n", journalPath.c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("[TimeMachine] Replaying journal: %s\n", journalPath.c_str());

    // ── Read journal entries from disk ────────────────────────────────────────
    // Open read-only: we only need the on-disk bytes, no writes.
    Journal journal(journalPath, Journal::SyncPolicy::GroupCommit, 64);
    auto entries = journal.readAll(/*validateCRC=*/true, /*validateSequence=*/false);

    if (entries.empty()) {
        std::fprintf(stderr, "[TimeMachine] No valid entries found in journal.\n");
        return 1;
    }

    // Anchor the cutoff to the first entry. Saturating add so a huge --to
    // means "everything" rather than wrapping to "nothing".
    uint64_t stopTimestamp = UINT64_MAX;
    if (stopOffsetNs != UINT64_MAX) {
        const uint64_t firstTs = entries.front().timestamp;
        stopTimestamp = (stopOffsetNs > UINT64_MAX - firstTs)
                            ? UINT64_MAX
                            : firstTs + stopOffsetNs;
        std::printf("[TimeMachine] First entry ts=%llu; stopping at ts=%llu "
                    "(+%llu ns)\n",
                    (unsigned long long)firstTs,
                    (unsigned long long)stopTimestamp,
                    (unsigned long long)stopOffsetNs);
    }

    // ── Replay into a fresh engine ────────────────────────────────────────────
    // Stop-at-timestamp gate: keep the entries up to the first one past
    // stopTimestamp, then replay them the way a restart does (replayEntries).
    uint64_t lastTs = 0;
    size_t   kept   = 0;
    while (kept < entries.size() && entries[kept].timestamp <= stopTimestamp) {
        lastTs = entries[kept].timestamp;
        ++kept;
    }
    entries.resize(kept);

    MatchingEngine engine;
    engine.start();
    const size_t replayed = engine.replayEntries(entries);

    // ── Summary ───────────────────────────────────────────────────────────────
    std::printf("[TimeMachine] Replayed %zu entries", replayed);
    if (lastTs > 0) {
        std::printf(", stopped at ts=%llu", (unsigned long long)lastTs);
    }
    std::printf("\n\n");

    // ── Print L2 book state ───────────────────────────────────────────────────
    // Clamp depth to MarketDataSnapshot::MAX_DEPTH
    if (depth > MarketDataSnapshot::MAX_DEPTH) {
        depth = MarketDataSnapshot::MAX_DEPTH;
    }

    std::printf("=== Book State ===\n");

    bool anyBook = false;
    for (SymbolId sym : engine.symbolIds()) {
        MarketDataSnapshot snap = engine.getSnapshot(sym, depth);
        if (snap.bidCount == 0 && snap.askCount == 0) continue;

        anyBook = true;
        std::printf("\nSymbol %u:\n", sym);

        // Print asks in reverse order (highest ask first, descending to best ask).
        for (size_t i = snap.askCount; i > 0; --i) {
            const auto& lvl = snap.asks[i - 1];
            std::printf("  ASK %2zu: %10.4f x %llu\n",
                        i,
                        toDouble(lvl.price),
                        (unsigned long long)lvl.totalQuantity);
        }

        // Print bids in order (best bid first, descending).
        for (size_t i = 0; i < snap.bidCount; ++i) {
            const auto& lvl = snap.bids[i];
            std::printf("  BID %2zu: %10.4f x %llu\n",
                        i + 1,
                        toDouble(lvl.price),
                        (unsigned long long)lvl.totalQuantity);
        }
    }

    if (!anyBook) {
        std::printf("  (no resting orders at this point in time)\n");
    }

    engine.stop();
    return 0;
}
