// JournalReplayCLI — command-line journal replay and inspection tool.
//
// Roadmap Phase 3, Week 9: Replay CLI
//
// Usage:
//   JournalReplayCLI --journal path/to/journal [options]
//
// Options:
//   --stats        Print summary statistics without replaying
//   --tail N       Show last N journal entries
//   --benchmark    Replay and measure throughput
//   --dump-orders  After replay, dump all resting orders

#include "MatchingEngine.h"
#include "Journal.h"
#include "Utils.h"
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include <unistd.h>

using namespace OrderMatcher;

// ─── Stats mode: read journal, count entries ─────────────────────────────────

void printStats(const std::string& journalPath) {
    Journal journal(journalPath);
    auto entries = journal.readAll(true, false);

    uint64_t addOrders = 0, cancels = 0, modifies = 0;
    uint64_t cancelReplaces = 0, snapshots = 0, sessionRecords = 0;

    for (const auto& e : entries) {
        switch (e.entryType) {
        case JournalEntry::Type::AddOrder:       addOrders++; break;
        case JournalEntry::Type::CancelOrder:    cancels++; break;
        case JournalEntry::Type::ModifyOrder:    modifies++; break;
        case JournalEntry::Type::CancelReplace:  cancelReplaces++; break;
        case JournalEntry::Type::Snapshot:       snapshots++; break;
        case JournalEntry::Type::TradingStateChange:
        case JournalEntry::Type::Uncross:        sessionRecords++; break;
        default: break;
        }
    }

    std::printf("=== Journal Statistics ===\n");
    std::printf("Path:            %s\n", journalPath.c_str());
    std::printf("Format:          v%u%s\n", journal.formatVersion(),
                journal.formatVersion() < JOURNAL_FORMAT_CURRENT
                    ? " (the next checkpoint rewrites it as the current format)" : "");
    std::printf("Log index:       %llu, term %llu\n",
                (unsigned long long)journal.lastPosition().index,
                (unsigned long long)journal.lastPosition().term);
    std::printf("Total entries:   %zu\n", entries.size());
    std::printf("  Add orders:    %llu\n", (unsigned long long)addOrders);
    std::printf("  Cancels:       %llu\n", (unsigned long long)cancels);
    std::printf("  Modifies:      %llu\n", (unsigned long long)modifies);
    std::printf("  CancelReplace: %llu\n", (unsigned long long)cancelReplaces);
    std::printf("  Snapshots:     %llu\n", (unsigned long long)snapshots);
    std::printf("  Session ctl:   %llu\n", (unsigned long long)sessionRecords);
}

// ─── Tail mode: show last N entries ──────────────────────────────────────────

void printTail(const std::string& journalPath, size_t count) {
    Journal journal(journalPath);
    auto entries = journal.readAll(true, false);

    size_t start = (entries.size() > count) ? entries.size() - count : 0;

    std::printf("=== Last %zu entries (of %zu total) ===\n",
                count, entries.size());

    for (size_t i = start; i < entries.size(); ++i) {
        const auto& e = entries[i];

        const char* typeName = "Unknown";
        switch (e.entryType) {
        case JournalEntry::Type::AddOrder:       typeName = "AddOrder"; break;
        case JournalEntry::Type::CancelOrder:    typeName = "CancelOrder"; break;
        case JournalEntry::Type::ModifyOrder:    typeName = "ModifyOrder"; break;
        case JournalEntry::Type::CancelReplace:  typeName = "CancelReplace"; break;
        case JournalEntry::Type::Snapshot:       typeName = "Snapshot"; break;
        case JournalEntry::Type::TradingStateChange: typeName = "TradingState"; break;
        case JournalEntry::Type::Uncross:        typeName = "Uncross"; break;
        case JournalEntry::Type::Counters:       typeName = "Counters"; break;
        case JournalEntry::Type::Position:       typeName = "Position"; break;
        case JournalEntry::Type::Outcome:        typeName = "Outcome"; break;
        case JournalEntry::Type::TermStart:      typeName = "TermStart"; break;
        default: break;
        }

        // index 0: the checkpoint's own record, not one in the log.
        std::printf("[%zu] index=%llu term=%llu %-14s sym=%llu oid=%llu pid=%llu %s p=%llu q=%llu\n",
                    i + 1,
                    (unsigned long long)e.logIndex,
                    (unsigned long long)e.term,
                    typeName,
                    (unsigned long long)e.symbolId,
                    (unsigned long long)e.orderId,
                    (unsigned long long)e.participantId,
                    e.side == Side::Buy ? "BUY " : "SELL",
                    (unsigned long long)e.price,
                    (unsigned long long)e.quantity);
    }
}

// ─── Replay + benchmark ──────────────────────────────────────────────────────

// False, with the reason on stderr, when the engine does not hold what the
// journal says: a book printed from it would look like any other.
bool replayedWhole(const MatchingEngine& engine) {
    const size_t refused = engine.restoreRefusals() + engine.replayRefusals();
    if (refused == 0) return true;
    std::fprintf(stderr, "Error: replay refused %zu record(s), named above: the book is not "
                         "the journaled one\n", refused);
    return false;
}

bool replayBenchmark(const std::string& journalPath) {
    MatchingEngine engine;
    if (!engine.enableJournal(journalPath)) return false;   // the Journal says why

    auto start = std::chrono::steady_clock::now();
    size_t entries = engine.replayJournal();
    auto end = std::chrono::steady_clock::now();

    double durationMs = std::chrono::duration<double, std::milli>(end - start).count();
    double entriesPerSec = (durationMs > 0)
        ? static_cast<double>(entries) / (durationMs / 1000.0) : 0;

    std::printf("=== Replay Benchmark ===\n");
    std::printf("Entries replayed: %zu\n", entries);
    std::printf("Duration:         %.1f ms\n", durationMs);
    std::printf("Throughput:       %.0f entries/sec\n", entriesPerSec);
    return replayedWhole(engine);
}

// ─── Replay + dump resting orders ────────────────────────────────────────────

bool replayAndDump(const std::string& journalPath) {
    MatchingEngine engine;
    if (!engine.enableJournal(journalPath)) return false;

    size_t entries = engine.replayJournal();
    std::printf("Replayed %zu entries\n\n", entries);

    // Every live order, in queue order: bids, asks, then those off the book
    // (stops, auction and on-close orders).
    std::printf("=== Resting Orders ===\n");
    size_t total = 0;
    for (SymbolId sym : engine.symbolIds()) {
        engine.getOrderBook(sym)->forEachOrderLocked([&](const Order& o) {
            ++total;
            std::printf("sym=%llu oid=%llu pid=%llu %s p=%llu q=%llu%s\n",
                        (unsigned long long)sym,
                        (unsigned long long)o.id,
                        (unsigned long long)o.participantId,
                        o.side == Side::Buy ? "BUY " : "SELL",
                        (unsigned long long)o.price,
                        (unsigned long long)o.remainingQty,
                        o.inBook ? "" : " (off the book)");
        });
    }
    std::printf("Total: %zu\n", total);
    return replayedWhole(engine);
}

// ─── Main ───────────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    std::string journalPath;
    bool doStats = false;
    bool doBenchmark = false;
    bool doDump = false;
    size_t tailCount = 0;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--journal") == 0 && i + 1 < argc) {
            journalPath = argv[++i];
        } else if (std::strcmp(argv[i], "--stats") == 0) {
            doStats = true;
        } else if (std::strcmp(argv[i], "--benchmark") == 0) {
            doBenchmark = true;
        } else if (std::strcmp(argv[i], "--dump-orders") == 0) {
            doDump = true;
        } else if (std::strcmp(argv[i], "--tail") == 0 && i + 1 < argc) {
            tailCount = std::stoull(argv[++i]);
        } else if (std::strcmp(argv[i], "--help") == 0) {
            std::printf("Usage: JournalReplayCLI --journal <path> [--stats] [--benchmark] [--dump-orders] [--tail N]\n");
            return 0;
        }
    }

    if (journalPath.empty()) {
        std::fprintf(stderr, "Error: --journal <path> is required\n");
        return 1;
    }

    // The Journal creates a file that is not there, and an empty one replays as
    // an empty book.
    if (::access(journalPath.c_str(), R_OK) != 0) {
        std::fprintf(stderr, "Error: %s: %s\n", journalPath.c_str(), std::strerror(errno));
        return 1;
    }

    if (doStats) {
        printStats(journalPath);
    } else if (tailCount > 0) {
        printTail(journalPath, tailCount);
    } else if (doDump && !doBenchmark) {
        return replayAndDump(journalPath) ? 0 : 1;
    } else {
        return replayBenchmark(journalPath) ? 0 : 1;
    }

    return 0;
}
