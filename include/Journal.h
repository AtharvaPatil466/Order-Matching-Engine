#pragma once

#include "Types.h"
#include <bit>
#include "FaultInjector.h"
#include "Metrics.h"
#include "StructuredLog.h"
#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

// Optional io_uring-backed journal write path (Linux only). Enabled when the
// build defines OB_HAVE_LIBURING (set by CMake when liburing is found). When
// absent — macOS, or Linux without liburing — the journal uses the classic
// fwrite + fdatasync path below, with identical durability semantics.
#if defined(__linux__) && defined(OB_HAVE_LIBURING)
#include <liburing.h>
#include <array>
#include <condition_variable>
#include <thread>
#endif

// Hardware CRC32-C intrinsics
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#elif defined(__SSE4_2__)
#include <nmmintrin.h>
#endif

namespace OrderMatcher {

inline uint32_t computeCRC32(const void* data, size_t length) {
    const uint8_t* bytes = static_cast<const uint8_t*>(data);
    uint32_t crc = 0xFFFFFFFF;

#if defined(__ARM_FEATURE_CRC32)
    while (length >= 8) {
        uint64_t val;
        __builtin_memcpy(&val, bytes, 8);
        crc = __crc32cd(crc, val);
        bytes += 8;
        length -= 8;
    }
    while (length-- > 0) {
        crc = __crc32cb(crc, *bytes++);
    }
#elif defined(__SSE4_2__)
    while (length >= 8) {
        uint64_t val;
        __builtin_memcpy(&val, bytes, 8);
        crc = static_cast<uint32_t>(_mm_crc32_u64(crc, val));
        bytes += 8;
        length -= 8;
    }
    while (length-- > 0) {
        crc = _mm_crc32_u8(crc, *bytes++);
    }
#else
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (int j = 0; j < 8; ++j) {
            crc = (crc >> 1) ^ (0x82F63B78 & (-(crc & 1)));
        }
    }
#endif

    return ~crc;
}

#pragma pack(push, 1)
// On-disk file header, written once at offset 0.
//
// Before this, the file was a bare array of packed structs: no magic, no
// length prefix, no version. Framing was implicit in sizeof(JournalEntry), so
// a layout change sliced an existing file on the wrong boundaries, failed
// every CRC, and read back as empty — indistinguishable from "nothing was
// ever written here".
//
// LEGACY DISCRIMINATION. A pre-header file begins with a JournalEntry, whose
// first byte is entryType — always 1..10. `magic` begins with 'O' (0x4F), which
// no entryType can be, so "starts with the magic" separates a headered file
// from a pre-header one with certainty rather than by probability. Files
// written before this header are still read, as bare records.
#pragma pack(push, 1)
struct JournalFileHeader {
    char     magic[8];       // "OBJRNL" + NUL padding
    uint32_t formatVersion;  // bump when the file or record layout changes
    uint32_t recordSize;     // sizeof(JournalEntry) as the writer saw it
    uint64_t contentEpoch;   // what the WRITER's records mean; see below
    // v4 only: a v1-v3 file's records start here, at JOURNAL_V3_HEADER_BYTES.
    uint64_t coveredIndex;   // log index this file's checkpoint covers; 0: none
    uint64_t coveredTerm;    // and the term of the record at that index
    uint32_t headerCrc;      // CRC32-C of everything before it
    // Drawn once, when the journal is new, and kept by every checkpoint: what a
    // report store's marks name it by (ReportStore.h). 0: written before this.
    // After the CRC, which older builds check over what is before it.
    uint32_t fileId;
};
#pragma pack(pop)

inline constexpr char     JOURNAL_MAGIC[8]    = {'O','B','J','R','N','L','\0','\0'};
inline constexpr uint32_t JOURNAL_FORMAT_V1   = 1;
// v2 adds the TradingStateChange and Uncross records (roadmap 1.8-H1, AUCT-1).
// The record layout is unchanged, so this build reads v1 too. The bump is for
// the other direction: a v1 build replaying a v2 file would skip the records it
// does not know and re-run every auction order as a continuous one, so it must
// refuse the file instead. A v1 file is marked v2 before its first new record.
inline constexpr uint32_t JOURNAL_FORMAT_V2      = 2;
// v3: a CancelReplace record's newQty is the order's new TOTAL, not its new
// leaves (1.5-E1), and the record says so (REPLACE_NEWQTY_IS_TOTAL). Same
// layout again, so this build reads v1 and v2. An older build would replay a
// total as leaves, so it must refuse the file; an older file is marked v3
// before its first new record, which is also why the meaning is carried per
// record — an upgraded file holds both kinds.
inline constexpr uint32_t JOURNAL_FORMAT_V3      = 3;
// v4: every record carries the TERM of the node that wrote it and its LOG INDEX
// (JournalEntry::term, ::logIndex), and the header says which index and term
// the file's checkpoint covers, so a record keeps one index across checkpoints
// and restarts (docs/HighAvailability.md 5.1). The records are longer, so a v3
// file is never upgraded in place: it stays v3, records appended to it
// included, until the next checkpoint rewrites it whole as v4. No file holds
// both. Its records read as term 0 with index = position. A v3 build refuses a
// v4 file by its version.
inline constexpr uint32_t JOURNAL_FORMAT_V4      = 4;
inline constexpr uint32_t JOURNAL_FORMAT_CURRENT = JOURNAL_FORMAT_V4;

// contentEpoch answers a different question from formatVersion, and conflating
// the two would be a lie in both directions. formatVersion is the LAYOUT
// contract: a mismatch means the records cannot be framed, so reading is unsafe
// and appending is destructive — which is why that check sets recoveryFailed_.
// contentEpoch is the CONTENT contract: the records frame perfectly, and what is
// in doubt is whether they describe only things clients actually did.
//
// It exists because the engine used to submit 200 synthetic Limit orders per
// symbol at boot, as participants 1 and 2, through the ordinary submit path —
// and enableJournal ran BEFORE that loop, so every journal written by such a
// build holds those orders. Deleting the loop stopped new ones appearing; wiring
// replay into boot then made the old ones come back, which is worse than either
// bug alone, because recovery restores fabricated liquidity and reports success.
//
// This field was `reserved`, written as 0 and never read, which is exactly what
// makes it usable: every pre-existing file already carries LEGACY without any
// migration, and older readers ignore it.
//
// Deciding what to DO about a legacy journal is not this class's job — the same
// split as fileIsOverlyPermissive, where Journal reports and the caller judges.
// Journal reports the epoch; the boot path, which owns the operator's override
// flag, chooses.
// Snapshot records use newQty — meaningful only to Modify and CancelReplace — as
// flags, so the record layout stays put and older readers simply ignore it.
// STOP_ELECTED: a stop already elected and waiting for execution budget; it
// must fire on the next sweep wherever the price is (PRIOR-9).
inline constexpr Quantity SNAPSHOT_STOP_ELECTED = 1;
// ICEBERG_SLICE: stopLimitPrice, which an iceberg does not use, carries what
// is left of its displayed slice; re-adding the order sliced it afresh. The
// flag, not the field, says so: an older record's stopLimitPrice holds
// whatever the client sent, and older readers test only the bit above.
inline constexpr Quantity SNAPSHOT_ICEBERG_SLICE = 2;
// PEG_QUEUE: not an order. After a book's orders, one record per peg in the
// order its reprice pass moves them, carrying only the id and this flag; each
// sends its peg to the back of that list, which rebuilds it. An older reader
// finds the order already restored and skips the record.
inline constexpr Quantity SNAPSHOT_PEG_QUEUE = 4;
// LOC_QUEUE: the same for the LOC orders a close released into the book, in
// the order the book tracks them, which is the order PostClose cancels the
// unfilled ones in. Restore put them back in level order.
inline constexpr Quantity SNAPSHOT_LOC_QUEUE = 8;
// Above the flags, an order's Snapshot record carries its arrivalSeq, the age
// an auction's self-cross resolution compares (MIDS-1); restore gives it back
// instead of a fresh one. 0, which every older record holds, carries none.
inline constexpr unsigned SNAPSHOT_ARRIVAL_SHIFT = 8;

inline constexpr uint64_t JOURNAL_EPOCH_LEGACY     = 0;  // may hold seeded orders
inline constexpr uint64_t JOURNAL_EPOCH_NO_SEEDING = 1;  // writer seeded nothing
inline constexpr size_t JOURNAL_V3_HEADER_BYTES = offsetof(JournalFileHeader, coveredIndex);
static_assert(JOURNAL_V3_HEADER_BYTES == 24 && sizeof(JournalFileHeader) == 48,
              "JournalFileHeader is on disk; changing its size needs a format "
              "version bump and a migration path");

struct JournalEntry {
    enum class Type : uint8_t {
        AddOrder = 1,
        CancelOrder = 2,
        ModifyOrder = 3,
        CancelReplace = 4,
        Snapshot = 5,
        // Format v2. A book's trading state changed to TradingState(quantity),
        // including the uncross that leaving an auction state runs.
        TradingStateChange = 6,
        // An explicit uncross that does not change the state.
        Uncross = 7,
        // Id counters (roadmap 1.4-D1): orderId = symbolId's next trade id (0:
        // none), quantity = the engine sequence-id lease (0: none). Written by
        // a checkpoint for every book and whenever the lease is extended.
        // A book's record also carries the prices its dropped trades left:
        // price = last trade, newPrice = the breaker's reference (0: none),
        // newQty = the last trade's quantity (0: none).
        // Safe to skip — an older reader restarts the counters, as it always
        // did — so it needs no format bump.
        Counters = 8,
        // A participant's position and order-to-trade counters on symbolId's
        // book, which only the trades a checkpoint drops would rebuild:
        // price = net position (buys - sells), quantity = orders submitted,
        // newQty = trades executed. Written by a checkpoint after the orders,
        // whose re-adds count again, so replay sets rather than adds. Safe to
        // skip like Counters: an older reader restarts them at 0, as it did.
        Position = 9,
        // An order update no other record causes: the worker refused a request
        // (post-only, FOK, a cancel of an unknown id) and changed no book.
        // Written only while a report store is open, so that every report has
        // a record and a participant's stream is a function of the journal
        // (TcpGateway.h, "Report streams"). orderId, quantity = remainingQty,
        // newQty = filledQty, price = lastFillPrice, displayQty = OrderStatus,
        // minQty = RejectReason, hidden = the event drew the book's event
        // number. Safe to skip like Counters: it changes nothing.
        Outcome = 10,
        // The first record of a primary elected by a quorum (docs/
        // HighAvailability.md 5.2): committing it commits every record of the
        // terms before it, which counting replicas alone may not. It changes
        // no book and causes no report. Safe to skip like Counters.
        TermStart = 11
    };

    Type entryType;
    // The record's position in its file, from 1. A checkpoint renumbers it;
    // the number that names a record for ever is logIndex.
    uint64_t sequenceNumber;
    uint64_t timestamp;
    OrderId orderId;
    ParticipantId participantId;
    SymbolId symbolId;
    Side side;
    Price price;
    Quantity quantity;
    OrderType orderType;
    TimeInForce timeInForce;
    uint64_t expiryTime;
    Price stopPrice;
    Price stopLimitPrice;
    Quantity displayQty;
    PegType pegType;
    Price pegOffset;
    Price trailAmount;
    Quantity minQty;
    bool hidden;
    Price newPrice;
    Quantity newQty;
    // v4 (see JOURNAL_FORMAT_V4). Both 0 on a checkpoint's own records, which
    // describe the state at the header's coveredIndex and are not in the log.
    uint64_t term;
    uint64_t logIndex;
    uint32_t checksum;
};
#pragma pack(pop)

// A v1-v3 record is the same bytes without term and logIndex.
inline constexpr size_t JOURNAL_V3_BODY_BYTES   = offsetof(JournalEntry, term);
inline constexpr size_t JOURNAL_V3_RECORD_BYTES = JOURNAL_V3_BODY_BYTES + sizeof(uint32_t);
static_assert(JOURNAL_V3_RECORD_BYTES == 134 && sizeof(JournalEntry) == 150,
              "JournalEntry is on disk; changing it needs a format version bump "
              "and a migration path");

// A place in the log: a record's index and term. {0, 0} is before the first.
struct LogPosition {
    uint64_t index{0};
    uint64_t term{0};
};

// Snapshot records also reuse newPrice, otherwise unused by them, for the
// order's executed quantity (cumQty). A replace's newQty is the order's new
// total, so it can only be re-applied against the fills the order had; a
// snapshot that kept only remainingQty restored a partially filled order as
// unfilled (1.5-E1). Older files carry 0 here: restored as unfilled, as before.
inline Quantity snapshotCumQty(const JournalEntry& e) {
    return static_cast<Quantity>(e.newPrice);
}

inline uint64_t snapshotArrivalSeq(const JournalEntry& e) {
    return e.newQty >> SNAPSHOT_ARRIVAL_SHIFT;
}

// A book's Counters record also carries, in expiryTime, the book's next
// arrivalSeq (0: none), so orders after a restart are younger than every
// restored one by the same margin as live.
inline uint64_t countersNextArrival(const JournalEntry& e) { return e.expiryTime; }

// An engine record (orderId 0) with participantId set carries the engine-wide
// kill switch (MatchingEngine::setKillSwitch): KILL_SWITCH_ENGAGED or
// KILL_SWITCH_RELEASED. 0, which every lease record and every older record
// holds, says nothing about it. Written on each change and by a checkpoint
// while engaged, so a restart does not release it (JOURNAL-5).
inline constexpr ParticipantId KILL_SWITCH_ENGAGED = 1;
inline constexpr ParticipantId KILL_SWITCH_RELEASED = 2;
inline bool countersKillSwitch(const JournalEntry& e, bool& engaged) {
    if (e.orderId != 0 || e.participantId == 0) return false;
    engaged = e.participantId == KILL_SWITCH_ENGAGED;
    return true;
}

// An engine record (orderId 0) with participantId 0, quantity 0 (what an older
// reader skips) and newQty GRADUATED_KILL_MARK carries one piece of the graduated
// kill switch (MatchingEngine::getKillSwitch), its kind in displayQty. A Begin
// starts the whole state, and the records after it add to it: a Throttle
// (participant in minQty, fraction's bits in price), a SymbolHalt or a
// SwitchHaltedBook (a book the switch halted, so releasing it resumes the book)
// in symbolId, a GlobalHalt. Written on every change and by a checkpoint while
// anything is set, so a restart keeps the participant and symbol scopes.
inline constexpr Quantity GRADUATED_KILL_MARK = 0x4752414455415445ULL;  // "GRADUATE"
enum class GraduatedKillRecord : uint8_t {
    Begin = 1, Throttle = 2, SymbolHalt = 3, GlobalHalt = 4, SwitchHaltedBook = 5
};
inline bool countersGraduatedKill(const JournalEntry& e, GraduatedKillRecord& kind) {
    if (e.orderId != 0 || e.participantId != 0 || e.quantity != 0 ||
        e.newQty != GRADUATED_KILL_MARK)
        return false;
    kind = static_cast<GraduatedKillRecord>(e.displayQty);
    return true;
}

// And, in displayQty, when the book's volatility-auction dwell started, plus
// one (0: not started), so a restart keeps the dwell's clock (JOURNAL-7).
inline bool countersVolatilityClock(const JournalEntry& e, uint64_t& start) {
    if (e.displayQty == 0) return false;
    start = e.displayQty - 1;
    return true;
}

// The start itself is recorded when it happens, so that a journal with no
// checkpoint since has it too: a Counters record like the graduated kill's (what
// an older reader skips) with this mark in newQty, the book in symbolId and the
// start in displayQty as above.
inline constexpr Quantity VOLATILITY_CLOCK_MARK = 0x564F4C434C4F434BULL;  // "VOLCLOCK"
inline bool countersClockStart(const JournalEntry& e, uint64_t& start) {
    return e.orderId == 0 && e.participantId == 0 && e.quantity == 0 &&
           e.newQty == VOLATILITY_CLOCK_MARK && countersVolatilityClock(e, start);
}

// And, when hidden is set, the low end of the price band the book anchored
// on its first resting order (no configured band) in stopPrice (JOURNAL-2).
inline bool countersAnchoredRange(const JournalEntry& e, Price& minPrice) {
    if (!e.hidden) return false;
    minPrice = e.stopPrice;
    return true;
}

// And, in minQty, the number the book's next event takes (0: none), so a
// report's sequenceId continues across a checkpoint and a restart.
inline uint64_t countersNextEvent(const JournalEntry& e) { return e.minQty; }

// An iceberg Snapshot's remaining slice; 0 restores nothing (see ICEBERG_SLICE).
inline Quantity snapshotIcebergSlice(const JournalEntry& e) {
    return (e.newQty & SNAPSHOT_ICEBERG_SLICE) ? static_cast<Quantity>(e.stopLimitPrice) : 0;
}

// CancelReplace records reuse quantity, unused by them, as flags. A record
// with REPLACE_NEWQTY_IS_TOTAL (every one written since format v3) carries the
// order's new total. One without it was written when newQty meant the new
// LEAVES — before roadmap 0.11 any leaves, under it only the order's current
// leaves on a partially filled order — so replay restates it as a total
// against the fills the order has at that point in the replay.
inline constexpr Quantity REPLACE_NEWQTY_IS_TOTAL = 1;

inline Quantity journaledReplaceTotal(const JournalEntry& e, Quantity cumQty) {
    return (e.quantity & REPLACE_NEWQTY_IS_TOTAL) ? e.newQty : cumQty + e.newQty;
}

// The state a TradingStateChange record carries, and for PreOpen its trading
// date (expiryTime; 0 = undated, which is also what older records hold).
inline TradingState journaledTradingState(const JournalEntry& e) {
    return static_cast<TradingState>(e.quantity);
}

// Replays a session-control record onto a book: every journal reader applies
// these the same way. A template so this header need not include OrderBook.h.
template <typename Book>
void applySessionRecord(Book& book, const JournalEntry& e) {
    if (e.entryType == JournalEntry::Type::TradingStateChange) {
        if (journaledTradingState(e) == TradingState::PreOpen)
            book.beginSession(static_cast<uint32_t>(e.expiryTime));  // restores the date
        else
            book.setTradingState(journaledTradingState(e));
    }
    else if (e.entryType == JournalEntry::Type::Uncross)
        book.uncross();
}

// Replays a Position record onto its book, the same way for every reader.
template <typename Book>
void applyPositionRecord(Book& book, const JournalEntry& e) {
    book.restorePosition({e.participantId, e.price, e.quantity, e.newQty});
}

class Journal {
    friend class JournalTail;   // reads the file as this class lays it out
public:
    enum class SyncPolicy : uint8_t {
        Immediate,
        GroupCommit
    };

    explicit Journal(const std::string& filePath,
                     SyncPolicy syncPolicy = SyncPolicy::GroupCommit,
                     size_t batchSize = 64)
        : filePath_(filePath), syncPolicy_(syncPolicy),
          batchSize_(batchSize == 0 ? 1 : batchSize) {
        // NOTE: the stale-".tmp" cleanup deliberately does NOT live here.
        // Constructing a Journal must not modify anything on disk, because
        // several consumers construct one purely to READ — ResearchHarness
        // and the CLI tools. Removing the sibling here meant a reader of a
        // live journal DELETED the writer's in-progress checkpoint: the writer
        // went on writing to an unlinked inode, its rename failed with ENOENT,
        // and the checkpoint silently never happened.
        // The cleanup now runs in prepareRewrite(), which is the only place
        // that is about to create a .tmp and therefore the only place that
        // has any business removing a stale one.

        // A file this open creates is a new directory entry: synced before
        // its first record (writePendingHeader), not here, so a reader that
        // creates an empty file by opening it syncs nothing (DA-5).
        dirSyncPending_ = ::access(filePath_.c_str(), F_OK) != 0;
        open("ab+");
        sequence_ = recoverSequenceFromDisk();
        checkRecoverable();

#if defined(__linux__) && defined(OB_HAVE_LIBURING)
        // io_uring_queue_init(entries, ring, flags) returns 0 on success or
        // -errno on failure (e.g. kernel < 5.1, or blocked by a seccomp /
        // container policy). On any failure we leave useIoUring_ = false and
        // the journal transparently uses the classic fwrite + fdatasync path —
        // behaviour-identical, just without the ring. (io_uring_queue_init(3))
        useIoUring_ = (io_uring_queue_init(kRingDepth, &ring_, 0) == 0);
        if (useIoUring_) {
            // Pre-size each inflight slot's copy buffer so the hot commit path
            // never allocates (Hazard A). Then start the completion reaper that
            // fires onDurable_ once the write→fdatasync chain is durable.
            for (auto& slot : inflight_) {
                slot.buf.reserve(batchSize_);
            }
            reaper_ = std::thread([this] { reaperLoop(); });
        }
#endif
    }

    ~Journal() {
        flush();  // commits + drains the final batch; reaper fires its onDurable
#if defined(__linux__) && defined(OB_HAVE_LIBURING)
        // After flush() the ring is idle (inflightCount_ == 0). Stop and join
        // the reaper BEFORE closing the fd / tearing the ring down, so it can
        // never touch a closed fd or a freed ring. (io_uring_queue_exit(3))
        stopReaper();
#endif
        close();
#if defined(__linux__) && defined(OB_HAVE_LIBURING)
        if (useIoUring_) {
            io_uring_queue_exit(&ring_);
            useIoUring_ = false;
        }
#endif
    }

    Journal(const Journal&) = delete;
    Journal& operator=(const Journal&) = delete;

    void logAddOrder(OrderId id, ParticipantId pid, SymbolId sym, Side side, Price price,
                     Quantity qty, OrderType type, TimeInForce tif = TimeInForce::GTC,
                     uint64_t expiry = 0, Price stopPrice = 0, Price stopLimitPrice = 0,
                     Quantity displayQty = 0, PegType pegType = PegType::None,
                     Price pegOffset = 0, Price trailAmount = 0, Quantity minQty = 0,
                     bool hidden = false) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::AddOrder;
        entry.timestamp = now();
        entry.orderId = id;
        entry.participantId = pid;
        entry.symbolId = sym;
        entry.side = side;
        entry.price = price;
        entry.quantity = qty;
        entry.orderType = type;
        entry.timeInForce = tif;
        entry.expiryTime = expiry;
        entry.stopPrice = stopPrice;
        entry.stopLimitPrice = stopLimitPrice;
        entry.displayQty = displayQty;
        entry.pegType = pegType;
        entry.pegOffset = pegOffset;
        entry.trailAmount = trailAmount;
        entry.minQty = minQty;
        entry.hidden = hidden;
        appendEntry(entry);
    }

    // symbolId is REQUIRED, not defaulted.
    //
    // These three records used to carry no symbol at all — the field existed
    // and stayed zero-filled — so replay could only find the order by scanning
    // every book for its id. That is correct exactly while order ids are
    // globally unique, and nothing enforces that: the duplicate check is
    // per-book (OrderBook::addOrder). Two participants on different symbols
    // using overlapping id ranges is ordinary, and the scan then cancels
    // whichever book it reaches first — silently losing a resting order on
    // recovery. Reproduced in JournalCrashTest::testDuplicateIdAcrossSymbols.
    //
    // A default of 0 would hide exactly the omissions that caused this, since
    // 0 is a legal SymbolId. Required means the compiler names every site.
    void logCancelOrder(OrderId id, SymbolId symbolId) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::CancelOrder;
        entry.timestamp = now();
        entry.orderId = id;
        entry.symbolId = symbolId;
        appendEntry(entry);
    }

    void logModifyOrder(OrderId id, SymbolId symbolId, Quantity newQty) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::ModifyOrder;
        entry.timestamp = now();
        entry.orderId = id;
        entry.symbolId = symbolId;
        entry.newQty = newQty;
        appendEntry(entry);
    }

    void logCancelReplace(OrderId id, SymbolId symbolId, Price newPrice,
                          Quantity newQty) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::CancelReplace;
        entry.quantity = REPLACE_NEWQTY_IS_TOTAL;  // newQty: the new total
        entry.timestamp = now();
        entry.orderId = id;
        entry.symbolId = symbolId;
        entry.newPrice = newPrice;
        entry.newQty = newQty;
        appendEntry(entry);
    }

    void logSnapshot(OrderId id, ParticipantId pid, SymbolId sym, Side side, Price price,
                     Quantity remainingQty, OrderType type, TimeInForce tif = TimeInForce::GTC,
                     uint64_t expiry = 0, Price stopPrice = 0, Price stopLimitPrice = 0,
                     Quantity displayQty = 0, PegType pegType = PegType::None,
                     Price pegOffset = 0, Price trailAmount = 0, Quantity minQty = 0,
                     bool hidden = false, bool stopElected = false,
                     Quantity cumQty = 0, Quantity icebergSlice = 0,
                     uint64_t arrivalSeq = 0) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Snapshot;
        entry.newQty = (stopElected ? SNAPSHOT_STOP_ELECTED : 0) |
                       (icebergSlice != 0 ? SNAPSHOT_ICEBERG_SLICE : 0) |
                       (arrivalSeq << SNAPSHOT_ARRIVAL_SHIFT);
        entry.newPrice = static_cast<Price>(cumQty);  // see snapshotCumQty
        entry.timestamp = now();
        entry.orderId = id;
        entry.participantId = pid;
        entry.symbolId = sym;
        entry.side = side;
        entry.price = price;
        entry.quantity = remainingQty;
        entry.orderType = type;
        entry.timeInForce = tif;
        entry.expiryTime = expiry;
        entry.stopPrice = stopPrice;
        entry.stopLimitPrice = icebergSlice != 0 ? static_cast<Price>(icebergSlice)
                                                 : stopLimitPrice;
        entry.displayQty = displayQty;
        entry.pegType = pegType;
        entry.pegOffset = pegOffset;
        entry.trailAmount = trailAmount;
        entry.minQty = minQty;
        entry.hidden = hidden;
        appendEntry(entry);
    }

    // Session control. Replay applies them to the book in journal order, so
    // the orders around an auction are re-run under the same states (AUCT-1).
    void logTradingState(SymbolId symbolId, TradingState state, uint32_t tradingDate = 0) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::TradingStateChange;
        entry.timestamp = now();
        entry.symbolId = symbolId;
        entry.quantity = static_cast<Quantity>(state);
        entry.expiryTime = tradingDate;
        appendEntry(entry);
    }

    void logUncross(SymbolId symbolId) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Uncross;
        entry.timestamp = now();
        entry.symbolId = symbolId;
        appendEntry(entry);
    }

    void logCounters(SymbolId symbolId, uint64_t nextTradeId, uint64_t sequenceLease,
                     Price lastTradePrice = 0, Price referencePrice = 0,
                     Quantity lastTradeQty = 0, uint64_t nextArrival = 0,
                     bool anchored = false, Price anchoredMin = 0,
                     bool volatilityStarted = false, uint64_t volatilityStart = 0,
                     uint64_t nextEvent = 0) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Counters;
        entry.expiryTime = nextArrival;  // see countersNextArrival
        entry.hidden = anchored;         // see countersAnchoredRange
        entry.stopPrice = anchoredMin;
        entry.minQty = nextEvent;        // see countersNextEvent
        entry.displayQty = volatilityStarted ? volatilityStart + 1 : 0;  // see countersVolatilityClock
        entry.timestamp = now();
        entry.symbolId = symbolId;
        entry.orderId = nextTradeId;
        entry.quantity = sequenceLease;
        entry.price = lastTradePrice;
        entry.newPrice = referencePrice;
        entry.newQty = lastTradeQty;
        appendEntry(entry);
    }

    // `u`: an OrderUpdate (a template so this header need not include OrderBook.h).
    template <typename Update>
    void logOutcome(SymbolId symbolId, const Update& u) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Outcome;
        entry.timestamp = now();
        entry.symbolId = symbolId;
        entry.orderId = u.orderId;
        entry.quantity = u.remainingQty;
        entry.newQty = u.filledQty;
        entry.price = u.lastFillPrice;
        entry.displayQty = static_cast<Quantity>(u.status);
        entry.minQty = static_cast<Quantity>(u.rejectReason);
        entry.hidden = u.sequenceNumber != 0;
        appendEntry(entry);
    }

    void logKillSwitch(bool engaged) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Counters;
        entry.timestamp = now();
        entry.participantId = engaged ? KILL_SWITCH_ENGAGED : KILL_SWITCH_RELEASED;
        appendEntry(entry);
    }

    void logGraduatedKill(GraduatedKillRecord kind, SymbolId symbolId = 0,
                          ParticipantId participant = 0, double fraction = 0.0) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Counters;
        entry.timestamp = now();
        entry.newQty = GRADUATED_KILL_MARK;
        entry.displayQty = static_cast<Quantity>(kind);
        entry.symbolId = symbolId;
        entry.minQty = participant;
        entry.price = std::bit_cast<Price>(fraction);
        appendEntry(entry);
    }

    void logVolatilityClock(SymbolId symbolId, uint64_t start) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Counters;
        entry.timestamp = now();
        entry.newQty = VOLATILITY_CLOCK_MARK;
        entry.displayQty = start + 1;
        entry.symbolId = symbolId;
        appendEntry(entry);
    }

    void logTermStart() {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::TermStart;
        entry.timestamp = now();
        appendEntry(entry);
    }

    void logPegQueue(OrderId id, SymbolId symbolId, Quantity queue = SNAPSHOT_PEG_QUEUE) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Snapshot;
        entry.newQty = queue;
        entry.timestamp = now();
        entry.orderId = id;
        entry.symbolId = symbolId;
        appendEntry(entry);
    }

    void logPosition(SymbolId symbolId, ParticipantId participantId, int64_t netPosition,
                     uint64_t ordersSubmitted, uint64_t tradesExecuted) {
        JournalEntry entry{};
        entry.entryType = JournalEntry::Type::Position;
        entry.timestamp = now();
        entry.symbolId = symbolId;
        entry.participantId = participantId;
        entry.price = netPosition;
        entry.quantity = ordersSubmitted;
        entry.newQty = tradesExecuted;
        appendEntry(entry);
    }

    // A standby's append (docs/HighAvailability.md 5.1): records another node
    // wrote, which keep their index, term and every other byte but the two that
    // belong to this file, their position in it (sequenceNumber) and the CRC
    // over that. True once all of them are durable here. False, `err` saying
    // why, and none of them taken, when they do not continue this journal: a
    // gap, a repeat, a term below the last record's or above this node's own
    // (setTerm: a term is durable before it is used), or a CRC that does not
    // check. False too when the disk takes only some: the journal has then
    // halted, or lastIndex() says how many it holds. Under the append lock.
    bool appendReplicated(std::span<const JournalEntry> entries, std::string& err) {
        const auto refuse = [&err](std::string why) {
            err = std::move(why);
            return false;
        };
        if (!file_ || recoveryFailed_ || halted())
            return refuse("the journal " + filePath_ + " takes no records");
        cutTornTail();   // first: a file torn in its header reads as v3 until then
        if (isV3_)
            return refuse("the journal " + filePath_ + " is in format v3, which has no terms");
        flush();
        if (halted() || !batch_.empty()) return refuse("the journal has records it cannot write");
        if (entries.empty()) return true;
        LogPosition at = lastPosition();
        if (!continuesLog(at, term_, entries, err)) return false;

        const uint64_t heldTerm = lastTerm_;
        batch_.assign(entries.begin(), entries.end());
        clearNumbers(batch_);
        entriesAppended_ += entries.size();
        lastTimestamp_ = entries.back().timestamp;
        lastTerm_ = entries.back().term;
        flush();
        if (halted()) return refuse("the journal halted while writing them");
        if (!batch_.empty()) {
            // The disk took a prefix. What it did not take was never here: the
            // sender has it, and sends it again from lastIndex().
            const size_t written = entries.size() - batch_.size();
            entriesAppended_ -= batch_.size();
            batch_.clear();
            lastTerm_ = written > 0 ? entries[written - 1].term : heldTerm;
        }
        if (durableIndex() < lastIndex()) {   // written, its sync skipped (a fault point)
            if (!syncFile()) {
                halt("syncing replicated records", errno);
                return refuse("the journal halted while syncing them");
            }
            durableIndex_.store(lastIndex(), std::memory_order_release);
        }
        return lastIndex() == entries.back().logIndex ||
               refuse("the disk took the records only through " + std::to_string(lastIndex()));
    }

    // A replica's cut (docs/HighAvailability.md 5.2): drop every record after
    // `index`, which another node's journal does not have. Durable before this
    // returns, and so before anything is written after it: a power cut that
    // brought the old records back behind new ones would leave a log no node
    // ever wrote. False, `err` saying why, with nothing changed, for an index
    // this journal does not have or one inside its checkpoint, whose records
    // are gone; false too when the disk fails, which halts the journal. Each
    // step is an event of the structured log. Under the append lock.
    bool truncateTo(uint64_t index, std::string& err) {
        const auto refuse = [&err](std::string why) {
            err = std::move(why);
            return false;
        };
        if (!file_ || recoveryFailed_ || halted())
            return refuse("the journal " + filePath_ + " cannot be cut");
        cutTornTail();
        if (isV3_)
            return refuse("the journal " + filePath_ + " is in format v3, which has no terms");
        flush();
        if (halted() || !batch_.empty()) return refuse("the journal has records it cannot write");
        const uint64_t last = lastIndex();
        if (index >= last) {
            return index == last || refuse("the journal ends at record " + std::to_string(last) +
                                           ", before " + std::to_string(index));
        }
        if (index < covered_.index)
            return refuse("a cut after record " + std::to_string(index) +
                          " would reach into the checkpoint, which covers the records through " +
                          std::to_string(covered_.index));

        const uint64_t keep = sequence_ - (last - index);   // records in the file, its own included
        uint64_t keptTerm = covered_.term;
        if (index > covered_.index) {
            char raw[sizeof(JournalEntry)];
            JournalEntry e{};
            if (::pread(fileno(file_), raw, sizeof raw,
                        static_cast<off_t>(dataOffset_ + (keep - 1) * sizeof raw)) !=
                    static_cast<ssize_t>(sizeof raw) ||
                !decodeRecord(raw, false, e) || e.logIndex != index)
                return refuse("record " + std::to_string(index) + " cannot be read back");
            keptTerm = e.term;
        }
        const auto step = [&](const char* name) {
            obSink().log(obEvent("journal.cut", LogSeverity::Warn)
                             .kv("step", std::string(name))
                             .kv("after", static_cast<unsigned long long>(index))
                             .kv("dropped", static_cast<unsigned long long>(last - index)));
        };
        step("begin");
        const size_t bytes = dataOffset_ + static_cast<size_t>(keep) * sizeof(JournalEntry);
        durableIndex_.store(index, std::memory_order_release);
        if (::ftruncate(fileno(file_), static_cast<off_t>(bytes)) != 0) {
            halt("cutting a divergent suffix", errno);
            return refuse("the journal halted while cutting");
        }
        step("truncated");
        if (!syncFile()) {
            halt("syncing the cut of a divergent suffix", errno);
            return refuse("the journal halted while syncing the cut");
        }
        step("durable");
        std::fseek(file_, 0, SEEK_END);
        sequence_ = keep;
        lastTerm_ = keptTerm;
        writtenUnsynced_ = 0;
        bytesOnDisk_.store(bytes, std::memory_order_relaxed);
        persistedEntries_.store(static_cast<size_t>(keep), std::memory_order_relaxed);
        return true;
    }

    // Do `entries` follow `at` in the log: each index one more than the last,
    // terms that never fall and are at most `maxTerm`, every CRC right? Moves
    // `at` past them; on false `err` names the first that does not.
    static bool continuesLog(LogPosition& at, uint64_t maxTerm,
                             std::span<const JournalEntry> entries, std::string& err) {
        LogPosition p = at;
        for (const JournalEntry& e : entries) {
            const LogPosition next{e.logIndex, e.term};
            const char* what =
                next.index != p.index + 1 ? "is not the next index"
                : next.term < p.term      ? "is of a lower term"
                : next.term > maxTerm     ? "is of a term above this node's"
                : e.checksum != computeCRC32(&e, offsetof(JournalEntry, checksum))
                    ? "fails its CRC" : nullptr;
            if (what) {
                err = "record " + std::to_string(next.index) + " of term " +
                      std::to_string(next.term) + " " + what + ": the log is at " +
                      std::to_string(p.index) + " of term " + std::to_string(p.term) +
                      ", this node's term is " + std::to_string(maxTerm);
                return false;
            }
            p = next;
        }
        at = p;
        return true;
    }

    // What a record says, wherever it is stored: its CRC without its position
    // in the file. Never 0.
    static uint32_t recordDigest(JournalEntry e) {
        e.sequenceNumber = 0;
        const uint32_t crc = computeCRC32(&e, offsetof(JournalEntry, checksum));
        return crc != 0 ? crc : 1;
    }

    // recordDigest() of the last record; 0 when a checkpoint has dropped it, or
    // there is none, or it is not on disk yet. Under the append lock.
    uint32_t lastDigest() const {
        char raw[sizeof(JournalEntry)];
        JournalEntry e{};
        if (!file_ || !batch_.empty() || sequence_ == 0 ||
            ::pread(fileno(file_), raw, recordBytes(),
                    static_cast<off_t>(dataOffset_ + (sequence_ - 1) * recordBytes())) !=
                static_cast<ssize_t>(recordBytes()) ||
            !decodeRecord(raw, isV3_, e) || e.logIndex == 0)
            return 0;
        return recordDigest(e);
    }

    std::vector<JournalEntry> readAll(bool validateCRC = true,
                                      bool validateSequence = false) {
        flush();
        return readEntriesFromPath(filePath_, validateCRC, validateSequence);
    }

    void flush() {
        if (!file_) {
            return;
        }

        settleSync();
        if (!batch_.empty()) {
            // Drain, do not commit once. commitBatch() writes a PREFIX and
            // deliberately keeps an unwritten suffix in batch_ for the next
            // commit when the write comes up short (a real short write, or an
            // injected torn write). One call therefore does not mean "the
            // batch is on disk", and every caller of flush() — readAll(),
            // truncate(), rewriteAtomically(), the destructor — assumes it
            // does. With SyncPolicy::Immediate and batch size 1 the gap could
            // not bite, because a single-entry batch either wrote or did not.
            // With a real batch it silently loses the suffix.
            //
            // Stop on no progress rather than spinning: if a commit writes
            // nothing at all, retrying cannot help, and the caller checks
            // pendingEntries() to find out.
            commitPending();
        } else {
            std::fflush(file_);
        }
        // Barrier: on the async io_uring path commitBatch() only *submits* the
        // durability chain — block here until the reaper has reaped it and
        // fired onDurable. On the synchronous path (macOS, or Linux without
        // liburing) this is a no-op: commits are already durable-and-acked
        // inline. Guarantees read-after-flush consistency for readAll(),
        // truncate(), rewriteAtomically(), and the destructor.
        drainCompletions();
    }

    // Block until every in-flight durability chain has been reaped and its
    // onDurable callback has fired. On the synchronous commit path this is a
    // no-op. Callers that submitted orders asynchronously use this to
    // establish a happens-before edge before observing onDurable side effects.
    void quiesce() { drainCompletions(); }

    void truncate() {
        if (halted()) return;   // the file is what a restart replays; keep it
        flush();
        // The records go, their indexes are spent: the empty file says so in
        // its header, or a restart would hand them out again.
        const LogPosition spent = lastPosition();
        batch_.clear();
        close();
        open("wb+");
        tornBytes_ = 0;   // the whole file was discarded on purpose
        sequence_ = 0;
        persistedEntries_.store(0, std::memory_order_relaxed);
        startAfter(spent);
        if (spent.index > 0) {
            writePendingHeader();
            if (!halted() && file_ && !syncFile()) halt("syncing the truncated journal", errno);
        }
    }

    // Split into prepare/commit so a caller can build the replacement OUTSIDE
    // the lock that guards appends. prepareRewrite() writes only <path>.tmp and
    // never touches this journal, so it is safe to run unlocked; commitRewrite()
    // does the flush/close/rename/open and must be called under that lock.
    //
    // The caller is responsible for the part this class cannot see: if anything
    // was appended between preparing and committing, the swap would discard it,
    // because the snapshot was built from a book state that predates it. See
    // MatchingEngine::checkpointInternal.
    bool rewriteAtomically(const std::function<void(Journal&)>& writer) {
        if (!prepareRewrite(writer, lastPosition())) return false;
        return commitRewrite();
    }

    // Build the replacement into <path>.tmp. Touches nothing owned by this
    // journal; safe to call without the caller's append lock held.
    //
    // It first asks the rewrite gate, which may block (setRewriteGate).
    //
    // `covered`: lastPosition() where the state `writer` describes was taken,
    // read under the append lock. The replacement's header carries it, and the
    // records after the checkpoint continue from it.
    bool prepareRewrite(const std::function<void(Journal&)>& writer, LogPosition covered) {
        // A halted journal's caller holds state the disk refused — the order
        // whose commit failed is in the book. A snapshot of that book would
        // make it durable after its client was told it was rejected.
        if (halted()) return false;
        {
            std::lock_guard<std::mutex> lock(gateMu_);
            if (rewriteGate_ && !rewriteGate_(covered.index)) return false;
        }
        const std::string tmpPath = filePath_ + ".tmp";
        // A previous rewrite that crashed between close() and rename() can
        // leave a stale sibling. Clear it here — the one place that is about
        // to write a new one — rather than in the constructor, where it made
        // every read-only consumer destructive.
        std::remove(tmpPath.c_str());
        bool snapshotComplete = false;
        uint64_t n = 0;
        {
            // GroupCommit, NOT Immediate-with-batch-1.
            //
            // The snapshot used to fsync once per entry, which is pure cost
            // for no guarantee: atomicity here comes from rename(2), and a
            // crash before that rename discards the temp file wholesale — the
            // original is untouched and a stale ".tmp" is removed on the next
            // open. Per-entry durability inside a file that only becomes real
            // at the rename protects nothing.
            //
            // What IS required is that the temp file's bytes be durable BEFORE
            // the rename, or a crash just after it could expose an entry whose
            // data never reached the platter. The temp.flush() below is that
            // barrier, and it is sufficient on its own.
            //
            // This mattered when checkpointInternal held journalMutex_ across
            // the whole call, blocking every worker's append for its duration.
            // Measured on a 20,000-order book: 53.8s before, 0.02s after. The
            // build now runs outside that lock entirely (prepareRewrite), so
            // what remains under it is the flush/close/rename/open.
            //
            // The batch bounds memory rather than durability: entries are held
            // until it fills, so a very large snapshot still commits in pieces
            // instead of buffering the whole book.
            constexpr size_t kSnapshotBatch = 4096;
            Journal temp(tmpPath, SyncPolicy::GroupCommit, kSnapshotBatch);
            // No time bound either (D3): nothing here is acked, and a commit
            // every 200 µs would put an fsync per ~2,000 entries back.
            temp.setMaxCommitDelay(std::chrono::nanoseconds::max());
            temp.truncate();
            // The rewrite INHERITS the source's content epoch. A checkpoint is
            // a snapshot of the book this journal built, so it can be no more
            // trustworthy than that journal was. Stamping it fresh laundered a
            // legacy journal: one boot under --replay-legacy-journal, then any
            // clean stop — gracefulShutdown checkpoints on every one — rewrote
            // the synthetic orders into a file marked trusted, and the next boot
            // replayed them with no flag and no refusal.
            temp.contentEpoch_ = contentEpoch_;
            if (fileId_ != 0) temp.fileId_ = fileId_;   // else it keeps its own new one
            // Its entry only matters once renamed, and the rename syncs it.
            temp.dirSyncPending_ = false;
            // The checkpoint's own records are not in the log.
            temp.checkpointRecords_ = true;
            temp.startAfter(covered);
            // Even with nothing resting: the header alone says what is covered.
            temp.writePendingHeader();
            writer(temp);
            temp.flush();
            // The snapshot is about to REPLACE the live journal, so publishing
            // a partial one loses resting orders permanently — worse than not
            // checkpointing at all. If flush() could not drain every entry
            // (a short or torn write), abandon the rewrite and leave the
            // original in place; the caller sees false and the pre-call state,
            // which is exactly the atomicity contract.
            //
            // Nothing pending is not enough on its own (JRN-4). appendEntry
            // DROPS entries, silently, when the file is not open or is refusing
            // appends, and then nothing is pending either. truncate()'s reopen
            // above fails that way on fd exhaustion, and this renamed a
            // zero-byte file over the live journal. So ask the file: it must be
            // exactly the header plus one record per entry appended, from a
            // journal that was accepting them, whose writes and fsync all
            // succeeded — a real write error halts the temp journal (D4) and
            // its unsynced bytes must never be renamed over the live file.
            n = temp.entriesAppended_;
            const uint64_t expectedBytes = sizeof(JournalFileHeader) + n * sizeof(JournalEntry);
            struct stat st{};
            snapshotComplete = temp.pendingEntries() == 0 && !temp.recoveryFailed_ &&
                               !temp.halted() &&
                               temp.file_ && ::fstat(fileno(temp.file_), &st) == 0 &&
                               static_cast<uint64_t>(st.st_size) == expectedBytes &&
                               (n > 0 || temp.syncFile());   // no commit synced the header
        }
        if (!snapshotComplete) {
            std::remove(tmpPath.c_str());
            return false;
        }
        preparedRecords_ = n;
        preparedCovers_ = covered.index;
        return true;
    }

    // Asked before a rewrite drops the records through `index`: true once nobody
    // reading the file needs them, false to skip this rewrite. For the
    // replication shipper; the engine's own gate (the report store's) is asked
    // before it. Any thread: once this returns, the old gate is not running.
    void setRewriteGate(std::function<bool(uint64_t index)> gate) {
        std::lock_guard<std::mutex> lock(gateMu_);
        rewriteGate_ = std::move(gate);
    }

    // Swap a prepared <path>.tmp over the live journal. MUST be called with the
    // caller's append lock held: it closes and reopens the file handle.
    //
    // `tail`: how many of the latest entries came AFTER the state the snapshot
    // was taken from. They are copied onto the end of the replacement before
    // the swap, so the caller can let appends run while the snapshot is built
    // (THR-13) — provided the snapshot is exactly the journal minus those
    // entries, which is the caller's to guarantee (MatchingEngine's cut). What
    // is covered plus the tail must be every entry appended: anything else
    // would discard a record, and give its index to another one after a
    // restart. Refused, the live journal left as it was.
    bool commitRewrite(uint64_t tail = 0) {
        const std::string tmpPath = filePath_ + ".tmp";
        if (halted()) {
            std::remove(tmpPath.c_str());
            return false;
        }

        // The rename discards the old file, torn tail and all; keep those bytes.
        cutTornTail();

        // Commit whatever is still batched before the handle closes.
        flush();
        const LogPosition last = lastPosition();
        if (halted() || !batch_.empty() || preparedCovers_ + tail != last.index ||
            (tail > 0 && !appendTailTo(tmpPath, tail))) {
            std::remove(tmpPath.c_str());
            return false;   // the live journal is untouched and still open
        }
        close();

        // Fault injection: simulate rename(2) failure (e.g., target on a
        // different filesystem, ENOSPC, EPERM). The original file is
        // untouched and still readable; rewriteAtomically must return
        // false. The atomicity contract — caller sees either the
        // pre-call state or the post-call state, never a partial — is
        // exactly what this test exercises.
        bool renameOk;
        if (FaultInjector::instance().shouldFail(
                "journal.checkpoint.rename_fail")) {
            std::remove(tmpPath.c_str());  // clean up the would-be tmp
            renameOk = false;
        } else {
            renameOk = (::rename(tmpPath.c_str(), filePath_.c_str()) == 0);
        }
        if (!renameOk) {
            open("ab+");
            sequence_ = recoverSequenceFromDisk();
            return false;
        }

        // The rename is a change to the directory, and durable only once the
        // directory is synced (JRN-9). Until then a power cut can bring the old
        // file back, and with it lose everything appended to the new one, so a
        // sync that fails halts the journal like any other (see halt()). Both
        // files describe the same book, so a restart from either loses nothing.
        const bool dirSynced = syncDirOf(filePath_);
        const int dirErr = errno;
        open("ab+");
        sequence_ = recoverSequenceFromDisk();
        persistedEntries_.store(static_cast<size_t>(sequence_),
                                std::memory_order_relaxed);
        if (!dirSynced) {
            halt("syncing the directory after the checkpoint rename", dirErr);
            return false;
        }
        if (lastIndex() != last.index) {   // the next record would reuse or skip one
            halt("reading back the log index after the checkpoint", 0);
            return false;
        }
        return true;
    }

    bool needsCheckpoint(size_t maxEntries, size_t maxBytes) const {
        return persistedEntries_.load(std::memory_order_relaxed) >= maxEntries ||
               bytesOnDisk() >= maxBytes;
    }

    void setMaxSizeMb(size_t mb) { maxSizeMb_ = mb; }
    size_t maxSizeMb() const { return maxSizeMb_; }

    uint64_t getSequence() const { return sequence_; }

    // The log index of the entry most recently appended: 1 for the first record
    // this journal ever held, plus 1 per record. Read it where you appended,
    // under the same lock. Batched entries count: a number is given back when
    // its commit fails and taken again when the entry is retried, so the sum
    // does not move. A HALTED journal holds entries that never reached the
    // disk; their indexes are not records, and a restart uses them again. Not
    // meaningful inside onDurable, which fires in the middle of a commit.
    //
    // One counter serves both numbers: the index is the position plus an offset
    // fixed when the file was opened, so whatever rewinds the one rewinds the
    // other.
    uint64_t lastIndex() const {
        // A batch being synced is numbered and still held in batch_.
        return sequence_ + batch_.size() - syncingEntries_ + indexOffset_;
    }

    // Every record up to this index is on stable storage. Any thread, no lock.
    // A record is in the file before it is durable, and a failed sync cuts it
    // out again, so nothing may leave this node past here. What an earlier
    // process wrote counts as durable once the file is opened; whoever sends
    // records away syncs the file once first (ReplicationShipper::start).
    uint64_t durableIndex() const { return durableIndex_.load(std::memory_order_acquire); }

    // Called after durableIndex() moved, on the writer's thread or the io_uring
    // reaper's, so that a shipper need not poll. It must not block, and must
    // not call back into the journal. Any thread; once this returns, the old
    // one is not running.
    void setDurableWake(std::function<void()> wake) {
        std::lock_guard<std::mutex> lock(wakeMu_);
        durableWake_ = std::move(wake);
    }

    // lastIndex() with that entry's term: what a checkpoint taken now covers.
    LogPosition lastPosition() const { return {lastIndex(), lastTerm_}; }

    // The term stamped on every later append (docs/HighAvailability.md 5.3),
    // from the node's TermStore. False, changing nothing, for one below a
    // record's already in the journal. Without a call, a journal continues at
    // the term it holds, 1 in a new one. A v3 file has nowhere to keep it: its
    // records stay term 0 until a checkpoint rewrites the file.
    bool setTerm(uint64_t term) {
        if (term == 0 || term < lastTerm_) return false;
        term_ = term;
        return true;
    }
    uint64_t term() const { return term_; }

    // The file's format: JOURNAL_FORMAT_CURRENT, or V3 for an older file that
    // no checkpoint has rewritten yet (v1, v2 and pre-header files take v3
    // records and are marked so before the first).
    uint32_t formatVersion() const { return isV3_ ? JOURNAL_FORMAT_V3 : JOURNAL_FORMAT_V4; }

    // That entry's timestamp (0: none this run), read under the same lock.
    uint64_t lastTimestamp() const { return lastTimestamp_; }

    // True when the journal opened a file it could not read at all and is
    // therefore refusing to append. See checkRecoverable().
    bool recoveryFailed() const { return recoveryFailed_; }

    // True once a real write or sync error has stopped this journal (roadmap
    // 1.4-D4; see halt()). Sticky: nothing clears it, so a restart is what
    // brings the journal back. Readable from any thread.
    bool halted() const { return halted_.load(std::memory_order_acquire); }

    // Whether the path still names the file that is open (haltIfFileGone). With
    // the caller's append lock held: a checkpoint swaps both.
    bool fileIsThere() const {
        int err = 0;
        return !file_ || isNamed(fileno(file_), filePath_, err);
    }
    // For a node that only takes another's records, and has no commit of its own
    // to notice: halts as the next commit would. True when this call halted it.
    // An error other than "no such file" proves nothing and is left to the next
    // commit. Under the append lock.
    bool haltIfIdleFileGone() {
        int err = 0;
        if (!file_ || halted() || isNamed(fileno(file_), filePath_, err) || (err != 0 && err != ENOENT))
            return false;
        haltIfFileGone();
        return halted();
    }

    // Group commit is bounded in TIME as well as count (roadmap 1.4-D3, JRN-3):
    // an append commits the batch once its oldest entry has waited this long.
    // A count bound alone left a quiet book's acked orders in batch_ for as
    // long as the quiet lasted, and kill -9 took them. Appends only see the
    // age when they happen, so a writer that goes quiet also calls
    // commitPending() before it idles (MatchingEngine's workers and TcpGateway
    // do). Ignored by Immediate, which commits every append.
    static constexpr std::chrono::microseconds kDefaultMaxCommitDelay{200};
    void setMaxCommitDelay(std::chrono::nanoseconds d) {
        maxCommitDelay_ = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(d).count());
    }

    // Commit everything batched now, without waiting for the batch to fill or
    // age: for a writer about to go idle, when nothing more will join it.
    // Unlike flush() it does not wait for an io_uring chain to become durable.
    // Stops on no progress (see flush()); a no-op when halted.
    void commitPending() {
        settleSync();
        while (!batch_.empty()) {
            const size_t before = batch_.size();
            commitBatch();
            if (batch_.size() >= before) break;
        }
    }

    // Whether commits go through io_uring: built with it, and the kernel allows it.
    bool usesRing() const {
#if defined(__linux__) && defined(OB_HAVE_LIBURING)
        return useIoUring_;
#else
        return false;
#endif
    }

    // ── A commit whose sync runs outside the append lock ──
    //
    // commitPending() holds the caller's append lock across the disk sync, so
    // every other writer waits it out, then syncs for itself. These three are
    // the same commit in parts, so that writers append meanwhile and the next
    // sync covers them all:
    //
    //     under the lock:   beginSync()    number, seal and write the batch
    //     without it:       runSync()      the disk sync
    //     under the lock:   settleSync()   report it durable, or halt
    //
    // One sync at a time, and nothing is written to the file during it: what is
    // appended waits in memory, so a sync that fails cuts back exactly its own
    // records. Whoever holds the lock and must write or close the file settles
    // the sync first (commitBatch and flush do), waiting for runSync(), which
    // takes no lock but syncMu_ and so always ends.
    //
    // beginSync() is false when there is nothing to sync, when one is running,
    // when the journal has halted, and on io_uring, whose chain syncs by itself.
    bool beginSync() {
        if (usesRing() || syncRunning()) return false;
        settleSync();
        return beginCommitSync();
    }

    // After a beginSync() that said true, on that thread, without the lock.
    void runSync() {
        int err = 0;
        const bool ok = !syncWanted_ || syncFd(syncingFd_) || (err = errno, false);
        {
            std::lock_guard<std::mutex> lk(syncMu_);
            syncOk_ = ok;
            syncErr_ = err;
            syncRunning_ = false;
            ++syncsRun_;
        }
        syncDone_.notify_all();
    }

    bool syncRunning() const {
        std::lock_guard<std::mutex> lk(syncMu_);
        return syncRunning_;
    }

    // Which sync is running, or none, read under the lock; then, without it, wait
    // for that one to end. Its caller settles it. One question, not two: a sync
    // that ended after syncRunning() said true was taken for the next one, which
    // may never come.
    std::optional<uint64_t> runningSync() const {
        std::lock_guard<std::mutex> lk(syncMu_);
        return syncRunning_ ? std::optional(syncsRun_) : std::nullopt;
    }
    void awaitSync(uint64_t running) const {
        std::unique_lock<std::mutex> lk(syncMu_);
        syncDone_.wait(lk, [&] { return syncsRun_ != running; });
    }

    // Take in the sync begun last, waiting for it if it still runs. A no-op
    // when it has been, or there was none.
    void settleSync() {
        if (syncingEntries_ == 0) return;
        bool ok = false;
        int err = 0;
        {
            std::unique_lock<std::mutex> lk(syncMu_);
            syncDone_.wait(lk, [this] { return !syncRunning_; });
            ok = syncOk_;
            err = syncErr_;
        }
        endCommitSync(ok, err);
    }

    // Appends stop committing by count and age: the owner syncs at the end of
    // each of its steps and before it idles, and an append that commits holds
    // the lock across a sync. For MatchingEngine, with a step-end hook.
    // io_uring's commits do not wait for the disk, and stay as they are.
    void commitOnlyWhenAsked(bool on) { commitOnlyWhenAsked_ = on; }

    // The append rule (the oldest entry has waited the commit delay) for a
    // writer that is idling and so has no append to apply it. True: sync now.
    bool commitDue() const {
        return !batch_.empty() && !syncRunning() &&
               now() - batch_.front().timestamp >= maxCommitDelay_;
    }

    // Cut a torn final write found at open (JRN-2, roadmap D2): fewer bytes
    // than one record after the last replayable one. That is what a crash
    // partway through a write leaves, and it cannot hold a record, so cutting
    // it loses nothing replay could use — while appending behind it would lose
    // every later entry. More than one record past the prefix is NOT cut: a
    // corrupt record may have valid ones behind it, and that stays refused
    // (checkRecoverable) for an operator to decide.
    //
    // The bytes are appended to <path>.torn and synced, with the directory,
    // before the cut, so nothing is discarded unseen. Not done at open, which
    // must stay read-only: JournalReplayCLI and ResearchHarness open live
    // journals, and cutting there would cut a writer's in-flight record. The
    // write path runs this before its first byte, so no writer can skip it;
    // bootJournal runs it at boot so the log says so then.
    // A no-op when there is nothing to cut. Failing to cut is a write failure,
    // and halts the journal (see halt()).
    //
    // Also where a writer finds out that it cannot write: a file this process
    // may read but not open for writing halts the journal here, before anything
    // is accepted.
    void cutTornTail() {
        haltIfNotOpen();
        if (tornBytes_ == 0 || !file_ || recoveryFailed_ || halted()) return;
        const int fd = fileno(file_);
        const std::string aside = filePath_ + ".torn";
        char torn[sizeof(JournalEntry)];
        if (::pread(fd, torn, tornBytes_, static_cast<off_t>(tornFrom_)) !=
            static_cast<ssize_t>(tornBytes_)) {
            halt("reading the torn tail", errno);
            return;
        }
        FILE* out = std::fopen(aside.c_str(), "ab");
        if (!out) {
            halt("opening " + aside, errno);
            return;
        }
        const bool saved = std::fwrite(torn, 1, tornBytes_, out) == tornBytes_ &&
                           std::fflush(out) == 0 && syncFd(fileno(out));
        const int saveErr = errno;
        std::fclose(out);
        if (!saved || !syncDirOf(filePath_)) {
            halt("saving the torn tail to " + aside, saveErr);
            return;
        }
        if (::ftruncate(fd, static_cast<off_t>(tornFrom_)) != 0 || !syncFd(fd)) {
            halt("cutting the torn tail", errno);
            return;
        }
        std::fseek(file_, 0, SEEK_END);
        std::fprintf(stderr,
            "[Journal] Cut a torn final write: %zu byte(s) after the last whole record\n"
            "          of %s (byte %zu), saved to %s.\n",
            tornBytes_, filePath_.c_str(), tornFrom_, aside.c_str());
        bytesOnDisk_.store(tornFrom_, std::memory_order_relaxed);
        if (tornFrom_ == 0) {
            // Not even a header survived: this is a new file now.
            beginNewFile();
            contentEpoch_ = JOURNAL_EPOCH_NO_SEEDING;
        }
        tornBytes_ = 0;
    }

    // What the writer's records MEAN — see JOURNAL_EPOCH_* above. LEGACY says
    // the file may hold synthetic orders the engine seeded at boot, so replaying
    // it would restore liquidity no client ever submitted. Reported rather than
    // acted on: the records frame correctly, so this is not a read error, and
    // whether to refuse or override is the boot path's call.
    uint64_t contentEpoch() const { return contentEpoch_; }

    // Which journal this is, whatever its name (JournalFileHeader). 0: not known.
    uint32_t fileId() const { return fileId_; }

    // How many entries form the longest CRC-valid CONTIGUOUS prefix of the file
    // as it was opened — what recovery can legitimately replay. Exposed so the
    // boot path can report it next to the number it actually replayed: an
    // operator who restarts into a short book needs both figures to tell a
    // truncated journal apart from one that replayed and was refused.
    // Zero for a fresh file, and no longer meaningful once this process appends.
    size_t strictPrefixEntries() const { return strictPrefixEntries_; }

    // Returns the number of header bytes at the front of `path`: the header
    // size when one is present, 0 for a pre-header file or one too short to
    // hold a header. Static so the read paths can use it without an instance.
    static size_t headerBytesOf(const std::string& path) {
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return 0;
        const size_t bytes = framingOf(f).headerBytes;
        std::fclose(f);
        return bytes;
    }

    const std::string& path() const { return filePath_; }

    // Post-barrier hook, reserved for the owning MatchingEngine: fired once per
    // batch, strictly after a successful commit, so the entries it counts are
    // fsync-durable on disk. `n` is the number of entries that just became
    // durable. See the contract on onDurable_.
    void setOnDurable(std::function<void(size_t)> fn) { onDurable_ = std::move(fn); }

    // Total entries handed to appendEntry() since construction. Pair with the
    // count reported to onDurable_ to learn which appends are durable.
    uint64_t entriesAppended() const { return entriesAppended_; }

    // Durability configuration, so a caller (or a test) can assert what a
    // journal it did not construct will actually do per append.
    SyncPolicy syncPolicy() const { return syncPolicy_; }
    size_t     batchSize()  const { return batchSize_; }

    // Entries appended but not yet on disk. Non-zero after flush() means the
    // write could not make progress; the caller must not treat the file as
    // complete.
    size_t pendingEntries() const { return batch_.size(); }
    // Tracked, not asked for.
    //
    // This used to fstat(2) on Linux and ftell() elsewhere. needsCheckpoint()
    // calls it on EVERY append — the entry-count disjunct in front of it is
    // false 249,999 times in 250,000 at the default threshold, so it never
    // short-circuits — and MatchingEngine::maybeTriggerAutoCheckpoint() makes
    // that a second journalMutex_ acquisition per journaled order. On Linux
    // that is a syscall per order inside the lock whose result is discarded
    // almost every time.
    //
    // Measured on x86 CI (AMD EPYC, ext4, fdatasync ~438us) with the disk
    // amortised away so the serialised region is visible: 980k appends/s with
    // the fstat, 4.88M/s without. It is invisible at the shipped batch of 64
    // because the fsync dominates there — which is exactly why it survived,
    // and why it is the first thing that binds on faster storage or a larger
    // batch. On macOS the same arm measured no difference at all, because
    // ftell() is userspace; a measurement taken only there would have called
    // this a non-issue.
    //
    // Counting written entries is also strictly more correct than ftell() was:
    // io_uring writes bypass the stdio stream, which is the reason Linux
    // needed the syscall in the first place. writeBatch() reports whole
    // entries landed regardless of mechanism.
    size_t bytesOnDisk() const {
        return bytesOnDisk_.load(std::memory_order_relaxed);
    }

protected:
    // Push a not-yet-numbered, not-yet-CRC'd entry into the batch. Both the
    // sequenceNumber and the checksum are assigned at commit time (see
    // commitBatch) so that:
    //   * On-disk sequences are contiguous even when a write is short —
    //     unwritten entries stay in batch_ and are renumbered on retry,
    //     never leaving a gap in the persistent log.
    //   * A process crash between log time and commit time loses entries
    //     that were never assigned a sequence, so no "phantom" sequence
    //     numbers are leaked into a recovery view of the world.
    void appendEntry(JournalEntry& entry) {
        haltIfNotOpen();   // and take the entry, as any halted journal does
        // Refuse to extend a file we could not read. See checkRecoverable():
        // appending here is what turns an unreadable journal into a
        // permanently unreadable one.
        if (recoveryFailed_) {
            return;
        }
        // A HALTED journal still takes the entry, into memory only: it counts
        // toward entriesAppended_, so a caller holding events behind this
        // ordinal (DurabilityGate) keeps holding them, instead of reading the
        // previous ordinal — already durable — and releasing them. commitBatch
        // writes nothing once halted.
        //
        // A torn tail goes first: when it is all the file holds, cutting it
        // decides the format the entry is numbered and sealed for.
        if (tornBytes_ != 0) cutTornTail();
        batch_.push_back(entry);
        lastTimestamp_ = entry.timestamp;
        if (!checkpointRecords_ && !isV3_) batch_.back().term = lastTerm_ = term_;
        // Append ordinal, distinct from sequenceNumber: sequences are assigned
        // at COMMIT time so a crash leaks no phantom numbers, which makes them
        // useless for identifying an entry that has only been appended. This
        // counts appends, and entries commit strictly FIFO, so comparing it
        // against the running total of committed entries tells a caller
        // exactly which appends are now durable. See DurabilityGate.
        ++entriesAppended_;

        if (syncPolicy_ == SyncPolicy::Immediate) {
            commitBatch();
            return;
        }
        if (commitOnlyWhenAsked_ && !usesRing()) return;
        // A sync running outside the lock is not waited for here: the entry
        // joins the batch after it.
        if ((batch_.size() >= batchSize_ ||
             now() - batch_.front().timestamp >= maxCommitDelay_) &&   // D3
            !syncRunning()) {
            commitBatch();
        }
    }

    // Persistence contract:
    //   1. Decide how many entries to attempt this commit (`toWrite`).
    //   2. Assign sequenceNumber, logIndex and CRC to that prefix only — these are the
    //      entries we are about to commit to disk.
    //   3. write(2) the prefix. A torn-write fault shrinks the prefix and
    //      keeps the unwritten suffix in batch_ for the next commit, its
    //      sequenceNumber and CRC reset to be re-assigned then. A REAL write
    //      error halts the journal instead (halt()): the prefix is cut from
    //      the file, sequence_ rewound, and the whole batch kept.
    //   4. syncFile (or skip it if the fsync_fail fault is armed). A real
    //      sync error halts the same way.
    //
    // This guarantees on-disk sequences are contiguous: a torn write loses
    // entries entirely (they stay in memory or are dropped on crash), but
    // never produces a gap in the persistent sequence stream. Strict
    // recovery (validateSequence=true) therefore returns the entire
    // CRC-valid prefix instead of stopping at a gap created by a partial
    // batch.
    void commitBatch() {
        if (!file_) {
            return;
        }
#if defined(__linux__) && defined(OB_HAVE_LIBURING)
        if (useIoUring_) {
            // Drains requeue_ internally — including a failed chain handed back
            // by the reaper — and only then checks halted(), then submits.
            commitBatchAsync();
            return;
        }
#endif
        // Halted: nothing more is written, and the batch stays where it is.
        if (halted() || batch_.empty()) {
            return;
        }
        commitBatchSync();
    }

    // Number the first `n` entries of batch_ and seal them with their CRC.
    void numberEntries(size_t n) {
        for (size_t i = 0; i < n; ++i) {
            JournalEntry& e = batch_[i];
            e.sequenceNumber = ++sequence_;
            if (!checkpointRecords_) e.logIndex = sequence_ + indexOffset_;
            e.checksum = computeCRC32(&e, isV3_ ? JOURNAL_V3_BODY_BYTES
                                                : offsetof(JournalEntry, checksum));
        }
    }

    // An entry back in memory has no number until its next commit gives it
    // one. Its term stays: that is the term it was appended in.
    static void clearNumbers(std::vector<JournalEntry>& entries) {
        for (auto& e : entries) {
            e.sequenceNumber = 0;
            e.logIndex = 0;
            e.checksum = 0;
        }
    }

    // Synchronous commit path: write(2) → fdatasync, then fire onDurable inline
    // once the sync is durable. Used on macOS, on Linux without liburing (or
    // when the ring failed to init), and as the io_uring SQE-exhaustion
    // fallback. A real error at either step halts the journal (see halt()).
    void commitBatchSync() {
        settleSync();
        if (!beginCommitSync()) return;
        runSync();
        settleSync();
    }

    // Up to the sync: true when runSync() is to follow. No sync is unsettled.
    bool beginCommitSync() {
        if (!file_ || halted() || batch_.empty()) {
            return false;
        }

        auto& fi = FaultInjector::instance();
        size_t toWrite = batch_.size();

        // Fault: simulate a short write at the OS layer — only the prefix
        // makes it to the buffer cache; the rest is "lost" from this
        // attempt and stays in batch_ for retry.
        bool tornWrite = fi.shouldFail("journal.commit.short_write");
        if (tornWrite) {
            toWrite = batch_.size() / 2;
        }

        if (toWrite == 0) {
            return false;  // nothing to do this round
        }

        // Assign sequence numbers + CRCs to the prefix we're about to write.
        //
        // offsetof on the pragma-packed JournalEntry is conditionally
        // supported in C++ (the struct contains scoped enums, so it
        // technically isn't standard-layout under strict GCC). Clang
        // and libstdc++-GCC both accept it; if a future toolchain
        // emits -Winvalid-offsetof, suppress at the build level
        // rather than rewriting the CRC range.
        numberEntries(toWrite);

        // Fault: bit-flip one byte in one entry of the prefix after CRC
        // assignment. Exercises CRC validation on recovery.
        if (fi.shouldFail("journal.commit.bit_flip")) {
            uint64_t r = fi.nextU64();
            size_t entryIdx = r % toWrite;
            size_t byteOff  = (r >> 16) % sizeof(JournalEntry);
            uint8_t bit     = uint8_t(1) << ((r >> 32) & 7);
            auto* bytes = reinterpret_cast<uint8_t*>(&batch_[entryIdx]);
            bytes[byteOff] ^= bit;
        }

        // The header goes down before the first record. If it cannot, the
        // journal has halted and nothing was written for this batch.
        haltIfFileGone();
        writePendingHeader();
        if (halted()) {
            keepUnwritten(toWrite);
            return false;
        }
        // Where this commit starts: the size a failure cuts the file back to.
        const size_t before = bytesOnDisk_.load(std::memory_order_relaxed);
        if (!writeBatch(toWrite)) {
            halt("writing journal records", errno, before);
            keepUnwritten(toWrite);
            return false;
        }

        // Durability barrier. The ack (onDurable_, fired below) must happen
        // STRICTLY AFTER a successful durable sync — never before, and never
        // when the sync was skipped or failed. Otherwise a client would hold an
        // ack for an entry a crash between flush and fsync then loses
        // (ack-before-fsync hazard).
        //
        // Fault: skip the durability barrier when armed, modelling an fsync
        // that did not make the data durable. (Data still sits in the buffer
        // cache; on a clean exit it is readable, but it is NOT durable, so we
        // must withhold the ack.)
        syncWanted_ = !fi.shouldFail("journal.commit.fsync_fail");
        syncingFd_ = fileno(file_);
        syncingFrom_ = before;
        syncingEntries_ = toWrite;
        std::lock_guard<std::mutex> lk(syncMu_);
        syncRunning_ = true;
        return true;
    }

    // The sync of the batch's first syncingEntries_ has ended.
    void endCommitSync(bool synced, int err) {
        const size_t toWrite = std::exchange(syncingEntries_, 0);
        // A REAL sync failure halts the journal — see halt(). The fault point
        // is a different thing: an fsync that has not happened YET, whose ack
        // is withheld and retried by design. Nothing was written behind these
        // records, so cutting back to where they start cuts only them.
        if (!synced) {
            halt("fdatasync", err, syncingFrom_);
            keepUnwritten(toWrite);
            return;
        }
        const bool durable = syncWanted_;

        if (durable) nowDurable(sequence_ + indexOffset_);

        // Only whole entries land, so this stays exact. Atomic because the
        // io_uring reaper reaches this path off the caller's thread, the same
        // reason persistedEntries_ is atomic.
        bytesOnDisk_.fetch_add(toWrite * recordBytes(), std::memory_order_relaxed);
        persistedEntries_.fetch_add(toWrite, std::memory_order_relaxed);
        // Counter cached at function-static scope — first call locks the
        // registry to allocate; subsequent calls hit the atomic directly.
        static auto& kEntriesCommitted = MetricsRegistry::instance().counter(
            "journal_entries_committed_total",
            "Total journal entries successfully written to disk");
        kEntriesCommitted.increment(toWrite);

        // Fire the callback ONLY after a successful durable sync (see the
        // durability barrier above). It runs synchronously on the writer
        // thread, so implementers should keep it short.
        //
        // `durable` is false only when the fsync_fail fault skipped the sync.
        // The bytes are not on stable storage, so they must not be acked —
        // withholding the ack is what closes the ack-before-fsync hazard.
        // A sync covers the whole file, so it also makes durable what earlier
        // skipped syncs wrote; those are acked now, keeping the count FIFO
        // with the appends DurabilityGate releases against (DA-7).
        const size_t acked = ackAfterSync(toWrite, durable);
        if (acked > 0 && onDurable_) {
            onDurable_(acked);
        }

        // Pop the persisted prefix. Anything past it stays in batch_ and
        // will be renumbered on the next commit. To keep that retry pure
        // (no stale CRCs/sequences), zero out those fields now.
        batch_.erase(batch_.begin(), batch_.begin() + static_cast<std::ptrdiff_t>(toWrite));
        clearNumbers(batch_);
    }

    void nowDurable(uint64_t index) {
        durableIndex_.store(index, std::memory_order_release);
        std::lock_guard<std::mutex> lock(wakeMu_);
        if (durableWake_) durableWake_();
    }

    // `n` entries were written; returns how many are now durable to report.
    // Written without a sync (the fsync_fail fault), they wait for the next
    // sync, which covers them too. Only ever touched by one committer at a
    // time: the writer, or the reaper under ringMu_ with no chain behind it.
    size_t ackAfterSync(size_t n, bool synced) {
        writtenUnsynced_ += n;
        if (!synced) return 0;
        const size_t all = writtenUnsynced_;
        writtenUnsynced_ = 0;
        return all;
    }

    // A commit of the first `n` entries did not happen: give back the sequence
    // numbers it assigned and leave every entry in batch_, unnumbered, exactly
    // as the fault-injected short write leaves its suffix.
    void keepUnwritten(size_t n) {
        sequence_ -= n;
        clearNumbers(batch_);
    }

#if defined(__linux__) && defined(OB_HAVE_LIBURING)
    // user_data layout: (slotIndex << 1) | isFsync. kStopUserData (all ones)
    // cannot collide — kInflightDepth is 8, so real tokens are <= 15.
    static uint64_t encodeUserData(uint32_t slotIdx, bool isFsync) {
        return (static_cast<uint64_t>(slotIdx) << 1) | (isFsync ? 1ull : 0ull);
    }

    // Async durability commit (Hazards A–D). Assigns sequence + CRC, copies the
    // prefix into a free inflight slot, submits a write→fdatasync linked chain,
    // and returns WITHOUT waiting. The reaper thread reaps both CQEs and fires
    // onDurable only once the chain is durable. Called on the writer thread.
    void commitBatchAsync() {
        // The ring appends at EOF, so the header has to be on disk before the
        // first record goes down this path as well. (A no-op once halted.)
        haltIfFileGone();
        writePendingHeader();
        // ── Hazard C: single outstanding durability chain ──
        // Block until the previous chain is fully reaped. On return the reaper
        // is idle, so the writer alone owns sequence_/batch_/requeue_. Then
        // fold back any real-short-write tail (rewind here keeps sequence_
        // writer-owned — the reaper never writes it).
        {
            std::unique_lock<std::mutex> lk(ringMu_);
            chainDone_.wait(lk, [this] { return inflightCount_ == 0; });
            if (pendingRewind_ > 0) {
                sequence_ -= pendingRewind_;
                pendingRewind_ = 0;
                batch_.insert(batch_.begin(), requeue_.begin(), requeue_.end());
                requeue_.clear();
            }
        }

        // Halted (by the chain just reaped, or before): the batch — now
        // including that chain's entries — stays held and nothing is written.
        if (halted() || batch_.empty()) {
            return;
        }
        // A v3 file's records are not batch_'s bytes, and the ring writes a
        // slot of entries as it is. No chain is in flight here, so the
        // synchronous path may write; a checkpoint ends this (v4).
        if (isV3_) {
            commitBatchSync();
            return;
        }

        auto& fi = FaultInjector::instance();
        size_t toWrite = batch_.size();

        // Fault: fault-injected short write — attempt only a prefix; the tail
        // stays in batch_ for the next commit (writer-side, exactly as the sync
        // path). Distinct from a *real* short write (write CQE returns fewer
        // bytes than asked), which the reaper hands back via requeue_.
        bool tornWrite = fi.shouldFail("journal.commit.short_write");
        if (tornWrite) {
            toWrite = batch_.size() / 2;
        }
        if (toWrite == 0) {
            return;
        }

        // Assign sequence numbers + CRCs to the prefix we're about to submit.
        numberEntries(toWrite);

        // Fault: bit-flip one byte after CRC assignment (exercises recovery).
        if (fi.shouldFail("journal.commit.bit_flip")) {
            uint64_t r = fi.nextU64();
            size_t entryIdx = r % toWrite;
            size_t byteOff  = (r >> 16) % sizeof(JournalEntry);
            uint8_t bit     = uint8_t(1) << ((r >> 32) & 7);
            auto* bytes = reinterpret_cast<uint8_t*>(&batch_[entryIdx]);
            bytes[byteOff] ^= bit;
        }

        // Fault: fsync_fail — model an fsync that did not make data durable. We
        // still submit the WRITE (data reaches the page cache, readable on a
        // clean exit) but omit the fdatasync link and withhold the ack.
        bool wantAck = !fi.shouldFail("journal.commit.fsync_fail");

        // ── Hazard B: two linked SQEs (write → fdatasync) ──
        struct io_uring_sqe* wsqe = io_uring_get_sqe(&ring_);
        struct io_uring_sqe* fsqe = wantAck ? io_uring_get_sqe(&ring_) : nullptr;
        if (!wsqe || (wantAck && !fsqe)) {
            // SQ ring exhausted — commit this batch synchronously. Safe: no
            // chain is inflight (drained above), so the fwrite append is
            // correctly ordered and does not touch the ring.
            commitBatchSync();
            return;
        }

        uint32_t slotIdx;
        {
            // ── Hazard A: copy the prefix into a pre-allocated inflight slot.
            // Populate the slot under the lock so the reaper (which reads it
            // under the same lock) has a happens-before edge — TSan-clean.
            std::lock_guard<std::mutex> lk(ringMu_);
            slotIdx = nextSlot_;
            nextSlot_ = (nextSlot_ + 1) % kInflightDepth;
            Inflight& slot = inflight_[slotIdx];
            slot.buf.assign(batch_.begin(),
                            batch_.begin() + static_cast<std::ptrdiff_t>(toWrite));
            slot.firstSeq = slot.buf.front().sequenceNumber;
            slot.count = static_cast<uint32_t>(toWrite);
            slot.lastIndex = sequence_ + indexOffset_;
            slot.startBytes = bytesOnDisk_.load(std::memory_order_relaxed);
            slot.writeRes = INT32_MIN;
            slot.fsyncRes = INT32_MIN;
            slot.submitErr = 0;
            slot.wantAck = wantAck;
            slot.pendingCqes = wantAck ? 2 : 1;
            slot.active = true;

            io_uring_prep_write(
                wsqe, fileno(file_), slot.buf.data(),
                static_cast<unsigned>(toWrite * sizeof(JournalEntry)),
                static_cast<unsigned long long>(-1));  // -1 → append at EOF
            io_uring_sqe_set_data64(wsqe, encodeUserData(slotIdx, /*isFsync=*/false));
            if (wantAck) {
                // IOSQE_IO_LINK: the fdatasync runs iff the write succeeds; a
                // failed write auto-cancels it (fsyncRes == -ECANCELED), so the
                // chain is durable only when BOTH CQEs report success.
                wsqe->flags |= IOSQE_IO_LINK;
                io_uring_prep_fsync(fsqe, fileno(file_), IORING_FSYNC_DATASYNC);
                io_uring_sqe_set_data64(fsqe, encodeUserData(slotIdx, /*isFsync=*/true));
            }
            inflightCount_ = 1;
        }
        // JRN-11: this return was ignored with inflightCount_ already 1, so a
        // submission the kernel refused left the writer waiting on chainDone_
        // for a chain that would never complete — forever. Now a refusal fails
        // the chain like a failed write: the reaper's finalizeChain halts the
        // journal and hands the entries back, run here when no CQE is coming.
        const int want = wantAck ? 2 : 1;
        int submitErr = 0;
        const int taken = submitPrepared(want, submitErr);
        if (taken < want) {
            // What the kernel did not take is still in the ring, where any
            // later submit — the shutdown NOP — would put it on the disk behind
            // the halt. Turn it into a NOP the reaper ignores. (prep_nop also
            // clears the link flag.)
            if (taken < 1) neuter(wsqe);
            if (wantAck) neuter(fsqe);
            bool finalizeNow = false;
            {
                std::lock_guard<std::mutex> lk(ringMu_);
                Inflight& slot = inflight_[slotIdx];
                slot.submitErr = submitErr != 0 ? submitErr : EIO;
                slot.pendingCqes = static_cast<uint16_t>(slot.pendingCqes - (want - taken));
                finalizeNow = slot.pendingCqes == 0;
            }
            if (finalizeNow) finalizeChain(slotIdx);
        }

        // Pop the submitted prefix; the slot owns the copy now. A fault-injected
        // short-write tail stays in batch_, renumbered on the next commit.
        batch_.erase(batch_.begin(),
                     batch_.begin() + static_cast<std::ptrdiff_t>(toWrite));
        clearNumbers(batch_);

        // Immediate means durable when the append RETURNS — the contract the
        // synchronous path always met, and the one the order-entry binary sends
        // its Ack on. This path used to submit the chain and return, leaving the
        // fsync to the reaper, so on an io_uring build an Ack could leave the
        // process before its entry was on disk and kill -9 in that window lost an
        // acknowledged order. Wait for the chain.
        //
        // It also makes DurabilityGate safe on this path. The gate has no lock,
        // and onDurable runs on the reaper: without the wait, the reaper's
        // release raced the writer's next capture. With it, the release happens
        // while this thread is blocked, and chainDone_ orders it before this
        // thread resumes. Callbacks must therefore not re-enter the journal.
        if (syncPolicy_ == SyncPolicy::Immediate) drainCompletions();
    }

    // Submit the `want` SQEs just prepared and return how many the kernel took
    // (JRN-11). Transient refusals — EINTR, EAGAIN, EBUSY (a full CQ, which the
    // reaper is draining) — are retried a bounded number of times; `err` is
    // the last refusal's errno.
    int submitPrepared(int want, int& err) {
        constexpr int kSubmitAttempts = 1000;
        int taken = 0;
        for (int attempt = 0; taken < want && attempt < kSubmitAttempts; ++attempt) {
            const int rc = FaultInjector::instance().shouldFail("journal.uring.submit_fail")
                               ? -EBUSY : io_uring_submit(&ring_);
            if (rc > 0) {
                taken += rc;
                continue;
            }
            err = -rc;
            if (rc != 0 && rc != -EINTR && rc != -EAGAIN && rc != -EBUSY) break;
            std::this_thread::yield();
        }
        return taken;
    }

    // Make a prepared, unsubmitted SQE harmless: a NOP whose completion the
    // reaper discards (kStopUserData outside shutdown).
    static void neuter(struct io_uring_sqe* sqe) {
        io_uring_prep_nop(sqe);
        io_uring_sqe_set_data64(sqe, kStopUserData);
    }

    // Reaper thread loop: reap CQEs, finalize chains, fire onDurable. Runs until
    // stopReaper() sets reaperStop_ and posts the NOP shutdown token.
    void reaperLoop() {
        for (;;) {
            struct io_uring_cqe* cqe = nullptr;
            // Bound worst-case reaper wakeup latency during quiet periods.
            // A bare io_uring_wait_cqe() blocks unboundedly until the next
            // completion (or the shutdown NOP), so a chain that completed just
            // after we parked — or a reaperStop_ set between iterations — could
            // sit unobserved. Peek first (non-blocking); only if the CQ is empty
            // do we block, and even then with a 1µs timeout so we loop back and
            // re-check reaperStop_ rather than parking indefinitely. Completion
            // processing below is byte-for-byte identical to the prior code.
            int rc = io_uring_peek_cqe(&ring_, &cqe);
            if (rc != 0 || !cqe) {
                struct __kernel_timespec ts{0, 1000};  // 1µs quiet-period cap
                rc = io_uring_wait_cqe_timeout(&ring_, &cqe, &ts);
            }
            if (rc < 0 || !cqe) {
                // ETIME (quiet-period timeout), EINTR, or spurious — exit if
                // we're shutting down, else loop back and peek again.
                if (reaperStop_.load(std::memory_order_acquire)) return;
                continue;
            }
            uint64_t ud = io_uring_cqe_get_data64(cqe);
            int res = cqe->res;
            io_uring_cqe_seen(&ring_, cqe);

            if (ud == kStopUserData) {
                if (reaperStop_.load(std::memory_order_acquire)) return;
                continue;
            }
            handleCqe(static_cast<uint32_t>(ud >> 1), (ud & 1ull) != 0, res);
        }
    }

    void handleCqe(uint32_t slotIdx, bool isFsync, int res) {
        {
            std::lock_guard<std::mutex> lk(ringMu_);
            Inflight& slot = inflight_[slotIdx];
            if (isFsync) {
                slot.fsyncRes = res;
            } else {
                slot.writeRes = res;
            }
            if (--slot.pendingCqes > 0) {
                return;  // await the paired CQE
            }
        }
        finalizeChain(slotIdx);
    }

    // Chain complete: compute durability, update counters, fire onDurable iff
    // durable, or — on a real error — halt and hand the chain back to the
    // writer; then free the slot.
    void finalizeChain(uint32_t slotIdx) {
        size_t written = 0;
        size_t acked = 0;
        bool durable = false;
        std::string failed;   // non-empty: what failed
        int failedErr = 0;
        size_t cutTo = 0;
        {
            std::lock_guard<std::mutex> lk(ringMu_);
            Inflight& slot = inflight_[slotIdx];

            // A REAL error halts the journal, exactly as the synchronous path
            // does — see halt(). The fault points cannot trip these:
            // short_write shrinks slot.count before submission, and fsync_fail
            // sets wantAck = false so no fsync is issued and fsyncRes is never
            // set, which is why the fsync check is gated on wantAck.
            const size_t wantBytes = slot.count * sizeof(JournalEntry);
            if (slot.submitErr != 0) {
                failed = "io_uring_submit";
                failedErr = slot.submitErr;
            } else if (slot.writeRes < 0) {
                failed = "io_uring write";
                failedErr = -slot.writeRes;
            } else if (static_cast<size_t>(slot.writeRes) != wantBytes) {
                failed = "io_uring write (short: " + std::to_string(slot.writeRes) +
                         " of " + std::to_string(wantBytes) + " bytes)";
            } else if (slot.wantAck && slot.fsyncRes != 0) {
                failed = "io_uring fdatasync";
                failedErr = slot.fsyncRes < 0 ? -slot.fsyncRes : 0;
            }

            if (!failed.empty()) {
                // None of the chain is durable, so all of it goes back to the
                // writer, which folds it in front of batch_ before anything
                // else (commitBatchAsync) and keeps holding it.
                requeue_.assign(slot.buf.begin(), slot.buf.end());
                clearNumbers(requeue_);
                pendingRewind_ = slot.count;
                cutTo = slot.startBytes;
            } else {
                written = slot.count;
                durable = slot.wantAck;
                if (durable) nowDurable(slot.lastIndex);
                acked = ackAfterSync(written, durable);   // DA-7, under ringMu_
            }
        }

        if (!failed.empty()) {
            // Outside ringMu_: halt() does I/O and logs. The writer cannot
            // touch the file meanwhile — inflightCount_ is still 1.
            halt(failed, failedErr, cutTo);
        }

        // persistedEntries_, bytesOnDisk_ + metric reflect bytes that reached
        // the file, regardless of the ack decision (matches the synchronous
        // path). bytesOnDisk_ used to be missing here, so on io_uring it counted
        // only the 24-byte header — after 200 appends, 24 against a 26,824-byte
        // file — and the size-based checkpoint, which reads it, could never fire.
        // It went unseen because no environment ran this path: CI has no
        // liburing, and Docker's default seccomp blocks io_uring at runtime.
        persistedEntries_.fetch_add(written, std::memory_order_relaxed);
        bytesOnDisk_.fetch_add(written * sizeof(JournalEntry), std::memory_order_relaxed);
        static auto& kEntriesCommitted = MetricsRegistry::instance().counter(
            "journal_entries_committed_total",
            "Total journal entries successfully written to disk");
        kEntriesCommitted.increment(written);

        // Fire the ack STRICTLY after durability, on this reaper thread. The
        // slot stays active (inflightCount_ still 1) until after the callback,
        // so quiesce() returning means the callback has run.
        if (durable && onDurable_ && acked > 0) {
            onDurable_(acked);
        }

        {
            std::lock_guard<std::mutex> lk(ringMu_);
            Inflight& slot = inflight_[slotIdx];
            slot.active = false;
            slot.buf.clear();
            inflightCount_ = 0;
        }
        chainDone_.notify_all();
    }

    // Stop and join the reaper. Called from the dtor AFTER flush() has drained
    // all real chains, so the ring is idle and the NOP is the only completion.
    void stopReaper() {
        if (!reaper_.joinable()) {
            return;
        }
        reaperStop_.store(true, std::memory_order_release);
        struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
        if (sqe) {
            io_uring_prep_nop(sqe);
            io_uring_sqe_set_data64(sqe, kStopUserData);
            io_uring_submit(&ring_);
        }
        reaper_.join();
    }
#endif  // __linux__ && OB_HAVE_LIBURING

    static uint64_t now() {
        // steady_clock — monotonic, unaffected by NTP step adjustments.
        // high_resolution_clock aliases system_clock on libstdc++ and
        // can move backwards on wall-clock corrections, which would
        // produce non-monotonic journal timestamps and break audit
        // replay / latency reconstruction.
        return static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
    }

private:
    void open(const char* mode) {
        file_ = std::fopen(filePath_.c_str(), mode);
        if (file_) {
            std::fseek(file_, 0, SEEK_END);
            establishHeader();
            std::fseek(file_, 0, SEEK_END);
            // Re-anchor the counter from the real file. Every path that
            // replaces the file underneath us — truncate(), commitRewrite() —
            // goes through close()/open(), so this is the single point where
            // the tracked size can drift back into agreement with the disk.
            const long size = std::ftell(file_);
            bytesOnDisk_.store(size > 0 ? static_cast<size_t>(size) : 0,
                               std::memory_order_relaxed);
        } else {
            openErrno_ = errno;   // a reader may carry on; a writer halts (below)
            bytesOnDisk_.store(0, std::memory_order_relaxed);
        }
    }

    // A journal with no file under it dropped every append while the engine
    // acknowledged each order as saved.
    void haltIfNotOpen() {
        if (!file_ && !halted()) halt("opening it for writing", openErrno_);
    }

    // Before each commit: the path still names the file that is open. One removed
    // or replaced under a running engine takes writes and syncs as before, and
    // the next start does not find it, with every order acknowledged since. One
    // stat a commit, next to a disk sync.
    void haltIfFileGone() {
        if (!file_ || halted()) return;
        int err = 0;
        if (isNamed(fileno(file_), filePath_, err)) return;
        halt("finding its file under its name (removed or replaced while in use)", err);
        std::fprintf(stderr,
            "          DO NOT stop this process yet: a restart would not find what was\n"
            "          acknowledged. The open file has it (on Linux /proc/%ld/fd/%d): copy\n"
            "          that back to the path first (docs/Runbook.md, \"Write failures\").\n",
            static_cast<long>(::getpid()), fileno(file_));
    }

    void close() {
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    JournalFileHeader makeHeader() const {
        JournalFileHeader h{};
        std::memcpy(h.magic, JOURNAL_MAGIC, sizeof(h.magic));
        h.formatVersion = JOURNAL_FORMAT_CURRENT;
        h.recordSize    = static_cast<uint32_t>(sizeof(JournalEntry));
        h.contentEpoch  = contentEpoch_;
        h.coveredIndex  = covered_.index;
        h.coveredTerm   = covered_.term;
        h.headerCrc     = computeCRC32(&h, offsetof(JournalFileHeader, headerCrc));
        h.fileId        = fileId_;
        return h;
    }

    size_t recordBytes() const { return isV3_ ? JOURNAL_V3_RECORD_BYTES : sizeof(JournalEntry); }

    // The file has nothing in it: it starts as a v4 one, its header owed.
    void beginNewFile() {
        pendingHeader_ = true;
        dataOffset_ = sizeof(JournalFileHeader);
        isV3_ = false;
        headerIsOld_ = false;
        while (fileId_ == 0) fileId_ = std::random_device{}();   // truncate() keeps the one it had
        startAfter({});
    }

    // An empty v4 file whose first record follows `covered` in the log.
    void startAfter(LogPosition covered) {
        covered_ = covered;
        indexOffset_ = checkpointRecords_ ? 0 : covered.index;
        lastTerm_ = covered.term;
        if (term_ < lastTerm_) term_ = lastTerm_;
    }

    // Copy this journal's last `k` records onto the end of the prepared
    // replacement at `tmpPath` and sync it: repositioned after its
    // preparedRecords_, with the index and term they always had (a v3 file's
    // records become v4 ones here). Every entry must be on disk already (commitRewrite flushes
    // first): appends commit strictly in order, so the last k appended are the
    // last k records. False, touching nothing here, when they are not.
    bool appendTailTo(const std::string& tmpPath, uint64_t k) {
        if (!file_ || halted() || !batch_.empty() || k > sequence_) return false;
        std::vector<char> raw(static_cast<size_t>(k) * recordBytes());
        const off_t from = static_cast<off_t>(dataOffset_ + (sequence_ - k) * recordBytes());
        if (::pread(fileno(file_), raw.data(), raw.size(), from) != static_cast<ssize_t>(raw.size()))
            return false;
        std::vector<JournalEntry> tail(static_cast<size_t>(k));
        for (size_t i = 0; i < tail.size(); ++i) {
            // Checked before it is sealed again: a record the disk damaged
            // must not leave here with a CRC that vouches for it.
            if (!decodeRecord(raw.data() + i * recordBytes(), isV3_, tail[i])) return false;
            tail[i].sequenceNumber = preparedRecords_ + i + 1;
            tail[i].checksum = computeCRC32(&tail[i], offsetof(JournalEntry, checksum));
        }
        const int fd = ::open(tmpPath.c_str(), O_WRONLY | O_APPEND);
        if (fd < 0) return false;
        const bool ok = writeAll(fd, tail.data(), tail.size() * sizeof(JournalEntry)) && syncFd(fd);
        ::close(fd);
        return ok;
    }

    // Put the header down before the first record. Called from both write
    // paths; a no-op after the first time, on pre-header files, and once halted.
    void writePendingHeader() {
        if (halted()) return;
        cutTornTail();   // never write behind a torn record
        upgradeOldHeader();
        if (halted() || !pendingHeader_ || !file_) return;
        // A file this journal created is not durable until its directory
        // entry is: a power cut could otherwise drop it with every record
        // acked into it (DA-5). Unsyncable, nothing is written or acked.
        if (dirSyncPending_) {
            if (!syncDirOf(filePath_)) {
                halt("syncing the directory of the new journal file", errno);
                return;
            }
            dirSyncPending_ = false;
        }
        // makeHeader() stamps this journal's own epoch: NO_SEEDING for a file
        // this build created, since it seeds no synthetic orders. A checkpoint
        // rewrite comes through
        // here too — prepareRewrite builds a fresh Journal over the temp file —
        // and copies the SOURCE's epoch in first, so a clean lineage stays
        // clean and a legacy one stays legacy. An earlier version stamped the
        // constant here and justified it as "a checkpoint of a clean journal is
        // stamped clean"; it also stamped a checkpoint of a legacy journal
        // clean, which laundered it on the next restart.
        const JournalFileHeader h = makeHeader();
        // Straight to the descriptor, like the records (see writeBatch), and
        // so before io_uring may touch the same fd. A header that did not land
        // halts the journal as a record would: everything written after it
        // would be framed wrongly.
        const size_t before = bytesOnDisk_.load(std::memory_order_relaxed);
        if (!writeAll(fileno(file_), &h, sizeof(h))) {
            halt("writing the journal header", errno, before);
            return;
        }
        pendingHeader_ = false;
        bytesOnDisk_.fetch_add(sizeof(JournalFileHeader), std::memory_order_relaxed);
    }

    // Mark an older file (v1, v2) v3 before anything is appended to it, since
    // what is appended may be a record an older build would misread. Not v4,
    // whose records are longer (see JOURNAL_FORMAT_V4). In
    // place, through its own descriptor: file_ is O_APPEND, where a positioned
    // write lands at EOF.
    void upgradeOldHeader() {
        if (!headerIsOld_) return;
        const uint32_t v = JOURNAL_FORMAT_V3;
        const int fd = ::open(filePath_.c_str(), O_WRONLY);
        const bool ok = fd >= 0 &&
            ::pwrite(fd, &v, sizeof(v), offsetof(JournalFileHeader, formatVersion)) ==
                static_cast<ssize_t>(sizeof(v)) &&
            syncFd(fd);
        const int err = errno;
        if (fd >= 0) ::close(fd);
        if (!ok) {
            halt("upgrading the journal header to format v3", err);
            return;
        }
        headerIsOld_ = false;
    }

    // Write the first `toWrite` entries of batch_ to the file. True when all
    // of them got there; false, errno set, when the kernel refused any byte.
    //
    // This is the synchronous commit half, used by commitBatchSync() (macOS,
    // Linux without liburing / ring-init-failed, and the io_uring
    // SQE-exhaustion fallback). The io_uring write is issued directly by
    // commitBatchAsync() as the first link of the durability chain.
    //
    // write(2), not fwrite. fwrite reports what reached the stdio BUFFER, and
    // ignoring the flush behind it is what let entries be reported durable
    // that were never written (JRN-4). Checking the flush was not enough
    // either once a failure stops being fatal: the refused bytes stay in that
    // buffer, and the fclose on the way out writes them after the cut — into
    // the file a restart replays. With no buffer there is nothing to push.
    bool writeBatch(size_t toWrite) {
        if (!isV3_) return writeAll(fileno(file_), batch_.data(), toWrite * sizeof(JournalEntry));
        std::vector<char> raw(toWrite * JOURNAL_V3_RECORD_BYTES);
        for (size_t i = 0; i < toWrite; ++i) {
            char* at = raw.data() + i * JOURNAL_V3_RECORD_BYTES;
            std::memcpy(at, &batch_[i], JOURNAL_V3_BODY_BYTES);
            std::memcpy(at + JOURNAL_V3_BODY_BYTES, &batch_[i].checksum, sizeof(uint32_t));
        }
        return writeAll(fileno(file_), raw.data(), raw.size());
    }

    // Write all of [data, data+len), retrying EINTR and resuming after a
    // partial write. False with errno set on the first refusal.
    static bool writeAll(int fd, const void* data, size_t len) {
        const char* p = static_cast<const char*>(data);
        while (len > 0) {
            const ssize_t n = ::write(fd, p, len);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) {   // no progress and no error: do not spin
                errno = EIO;
                return false;
            }
            p += n;
            len -= static_cast<size_t>(n);
        }
        return true;
    }

    // Halt this journal on a REAL I/O error from its write path (roadmap
    // 1.4-D4; JRN-4, JRN-7).
    //
    // Never "withhold the ack and carry on", for three reasons, each sufficient:
    //   * Both commit paths APPEND. A failed or short write can leave a torn
    //     record at EOF; anything appended after it is lost on replay, because
    //     recovery stops at the first record whose CRC does not check.
    //   * DurabilityGate releases client events against one FIFO count of
    //     committed entries. If this batch is skipped and a later one commits,
    //     that count advances across this batch, and the gate releases acks for
    //     exactly the orders that were dropped.
    //   * After fdatasync reports an error, Linux may already have dropped the
    //     dirty pages and marked them clean, so a retry "succeeds" with the data
    //     gone. PostgreSQL treats fsync failure as fatal for this reason.
    //
    // This used to abort the process (3c4322a): safe, but every session went
    // down with it and no client was told why. Halting keeps the process up:
    //   * what this commit put down is cut — ftruncate back to `cutTo`, then
    //     fsync — so the file holds exactly what was reported durable, and a
    //     restart replays neither a torn record nor an order a client was
    //     refused (the engine answers the failed request JournalHalted);
    //   * the entries stay in memory and are never reported durable: onDurable
    //     does not fire and the persisted counters do not move;
    //   * every later commit is a no-op, so nothing lands behind the failure;
    //   * the engine rejects every new request (MatchingEngine::submit*).
    // Sticky. Resuming in-process would mean rolling the in-memory book back
    // to the durable prefix, which is what a restart's replay does.
    // ponytail: restart required; an in-process resume is a product decision
    // nobody has made, and the cut makes it possible later.
    //
    // The fault-injection points are deliberately NOT routed here: short_write
    // shrinks the batch before it is written, and fsync_fail models an fsync
    // that has not happened yet — both are benign, retried or withheld by
    // design, and pinned by the chaos suites.
    static constexpr size_t kNoCut = SIZE_MAX;
    void halt(const std::string& what, int err, size_t cutTo = kNoCut) {
        bool cut = cutTo == kNoCut;
        if (!cut && file_) {
            const int fd = fileno(file_);
            cut = ::ftruncate(fd, static_cast<off_t>(cutTo)) == 0 && syncFd(fd);
        }
        halted_.store(true, std::memory_order_release);
        std::fprintf(stderr,
            "[Journal] HALTED: %s failed for %s%s%s.\n"
            "          %s\n"
            "          This journal writes nothing more and reports nothing more durable;\n"
            "          the engine rejects new requests (JournalHalted). Fix the disk and\n"
            "          restart: replay restores everything that was acknowledged.\n",
            what.c_str(), filePath_.c_str(), err ? ": " : "", err ? std::strerror(err) : "",
            cutTo == kNoCut ? "Nothing had been written for the failed operation."
            : cut ? "What the failed commit wrote was cut from the file again."
                  : "CUTTING what the failed commit wrote ALSO FAILED: the file may hold\n"
                    "          entries no client was told about. Check it before restarting.");
        obSink().log(obEvent("journal.halted", LogSeverity::Error)
                         .kv("path", filePath_)
                         .kv("operation", what)
                         .kv("errno", static_cast<long long>(err))
                         .kv("cut", static_cast<long long>(cut ? 1 : 0)));
        static auto& kWriteFailures = MetricsRegistry::instance().counter(
            "journal_write_failures_total",
            "Journal writes or syncs the disk refused; each one halts that journal");
        kWriteFailures.increment();
    }

    // Returns true iff the durable barrier actually made the bytes durable.
    // Callers gate the ack (onDurable_) on this: an ack may only be sent once
    // the data is provably on stable storage.
    bool syncFile() const {
        if (!file_) {
            return false;
        }
        // Synchronous durability barrier for commitBatchSync(). On the async
        // io_uring path the fdatasync is the SECOND link of the chain issued by
        // commitBatchAsync(), so it does not go through here.
        return syncFd(fileno(file_));
    }

public:
    // Also the report store's barrier (ReportStore.h).
    static bool syncFd(int fd) {
#ifdef __APPLE__
        return ::fcntl(fd, F_FULLFSYNC) == 0;
#else
        return ::fdatasync(fd) == 0;
#endif
    }

    // Whether `path` still names the file open as `fd`. If not, `err` is why it
    // cannot be found, or 0 when another file is there.
    static bool isNamed(int fd, const std::string& path, int& err) {
        struct stat open {}, named {};
        if (::fstat(fd, &open) != 0) return true;   // the next write will say
        const bool there = ::stat(path.c_str(), &named) == 0;
        err = there ? 0 : errno;
        return there && named.st_dev == open.st_dev && named.st_ino == open.st_ino;
    }

    // Make a new directory entry next to `path` durable. False, errno set, when
    // the directory cannot be opened or synced.
    static bool syncDirOf(const std::string& path) {
        const size_t slash = path.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "." : path.substr(0, slash + 1);
        const int fd = ::open(dir.c_str(), O_RDONLY);
        if (fd < 0) return false;
#ifdef __APPLE__
        // fsync on macOS stops at the drive's cache; F_FULLFSYNC is the barrier
        // (as in syncFd). A filesystem that refuses it on a directory still
        // gets fsync, as SQLite does.
        const bool ok = ::fcntl(fd, F_FULLFSYNC) == 0 || ::fsync(fd) == 0;
#else
        const bool ok = ::fsync(fd) == 0;
#endif
        const int err = errno;
        ::close(fd);
        errno = err;
        return ok;
    }

private:
    // ── Drain barrier (all platforms; body only on the async path) ──
    void drainCompletions() {
        settleSync();
#if defined(__linux__) && defined(OB_HAVE_LIBURING)
        if (useIoUring_) {
            std::unique_lock<std::mutex> lk(ringMu_);
            chainDone_.wait(lk, [this] { return inflightCount_ == 0; });
        }
#endif
    }

    // A journal that is at least one whole record long but yields ZERO valid
    // records did not merely fail to recover — it was not understood at all.
    //
    // Records carry no magic number, no length prefix and no version field:
    // the file is a bare array of packed structs and framing is implicit in
    // sizeof(JournalEntry). So a layout change slices an existing file on the
    // wrong boundaries, every record fails CRC, readEntriesFromPath returns
    // empty, and the engine starts with an EMPTY BOOK — then appends new
    // records to the same file, because it is opened "ab+". Silent, total,
    // and on the upgrade path: no error, no log line, exit code 0.
    //
    // This does not add framing. It makes the signature of that failure loud
    // and stops the second half of it: the journal refuses to append, so an
    // unreadable file is not also destroyed.
    //
    // Deliberately NOT tripped by a file shorter than one record. A crash
    // during the very first write leaves a partial record and no valid
    // entries, which is a legitimate torn write that recovery already
    // tolerates — the existing truncation tests depend on that.
    // Write the header on a brand-new file; validate it on an existing one.
    //
    // A mismatch is refused the same way an unreadable file is — but it can
    // SAY what is wrong, which is the whole point of having a version and a
    // record size on disk. "format version 2, this build writes 1" is a
    // different conversation from "every record failed CRC".
    void establishHeader() {
        if (!file_) return;
        dataOffset_ = 0;

        const long size = std::ftell(file_);
        if (size <= 0) {
            // Deferred, NOT written here. Opening must not modify the file:
            // ResearchHarness, JournalReplayCLI and TimeMachine all construct
            // a Journal purely to READ, and writing a header at construction
            // made a read-only consumer mutate the file it was reading. The
            // header goes down immediately before the first record instead.
            beginNewFile();
            return;
        }

        const Framing f = framingOf(file_);
        const JournalFileHeader& h = f.header;
        isV3_ = f.isV3;
        if (f.headerBytes == 0) {
            // Pre-header file: a bare array of records, still readable. Its
            // first byte is an entryType (1..10) and the magic starts with 'O',
            // so this is a definite answer, not a guess.
            dataOffset_ = 0;
            // Older than the header itself, so certainly older than the build
            // that stopped seeding orders.
            contentEpoch_ = JOURNAL_EPOCH_LEGACY;
            return;
        }

        dataOffset_ = f.headerBytes;
        contentEpoch_ = h.contentEpoch;
        fileId_ = isV3_ ? 0 : h.fileId;
        headerIsOld_ = h.formatVersion < JOURNAL_FORMAT_V3;
        if (h.formatVersion < JOURNAL_FORMAT_V1 || h.formatVersion > JOURNAL_FORMAT_CURRENT ||
            h.recordSize != recordBytes()) {
            recoveryFailed_ = true;
            std::fprintf(stderr,
                "[Journal] REFUSING TO APPEND: %s was written in journal format "
                "v%u with %u-byte records;\n"
                "          this build reads up to v%u, with %zu-byte records. Reading it "
                "would misframe every\n"
                "          record and start the engine with an EMPTY BOOK, and "
                "appending would make the\n"
                "          file permanently unreadable. Replay it with the build "
                "that wrote it, or\n"
                "          start from a checkpoint.\n",
                filePath_.c_str(), h.formatVersion, h.recordSize,
                JOURNAL_FORMAT_CURRENT, sizeof(JournalEntry));
            return;
        }
        if (!f.headerValid) {
            recoveryFailed_ = true;
            std::fprintf(stderr,
                "[Journal] REFUSING TO APPEND: the header of %s is damaged (its CRC does\n"
                "          not check). It says which log index the file continues from, so\n"
                "          neither replaying the file nor appending to it is safe. Restore\n"
                "          the file from a copy.\n",
                filePath_.c_str());
            return;
        }
        if (!isV3_) startAfter({h.coveredIndex, h.coveredTerm});
    }

    void checkRecoverable() {
        if (recoveryFailed_) return;   // the header already said why
        const size_t readable = persistedEntries_.load(std::memory_order_relaxed);
        if (readable > 0) {
            // Readable is not the same as recoverable, and this is the gap the
            // first version of this guard had.
            //
            // It decided purely on the LAX read — CRC checked, sequence not —
            // so a file whose records are individually intact but whose
            // sequence does not start at 1 looked healthy here. Recovery does
            // not use that read: replayJournal calls readAll(true, TRUE), and
            // strict mode expects the first record to be sequence 1 and stops
            // at the first gap. So a file like that yields records here and
            // ZERO to replay, and the engine starts with an empty book while a
            // full journal sits beside it — the exact failure this guard was
            // written to make loud, arriving through the one door it left open.
            //
            // Not reachable today: everything that writes a journal numbers
            // from 1. It becomes reachable the moment anything removes a
            // prefix — a compactor, a manual splice, a half-applied
            // migration — which is precisely when nobody would be looking.
            if (strictPrefixEntries_ == 0) {
                recoveryFailed_ = true;
                const JournalEntry first = readEntriesFromPath(filePath_, true, false).front();
                std::fprintf(stderr,
                    "[Journal] REFUSING TO APPEND: %s holds %zu readable "
                    "record(s), but recovery can\n"
                    "          use none of them: the first record is sequence "
                    "%llu, log index %llu, and\n"
                    "          replay requires sequence 1 and the index after the %llu "
                    "the header covers. Starting would\n"
                    "          serve an EMPTY BOOK from a full journal. Move "
                    "the file aside, or\n"
                    "          replay it with a build that understands its "
                    "numbering.\n",
                    filePath_.c_str(), readable,
                    (unsigned long long)first.sequenceNumber,
                    (unsigned long long)first.logIndex,
                    (unsigned long long)covered_.index);
                return;
            }
            refuseIfBytesPastReplayablePrefix();
            return;
        }
        // Record bytes, excluding any file header — a file holding nothing but
        // a header is a fresh journal, not an unreadable one.
        const size_t total = bytesOnDisk();
        const size_t bytes = total > dataOffset_ ? total - dataOffset_ : 0;
        if (bytes < recordBytes()) {
            refuseIfBytesPastReplayablePrefix();   // a torn first record
            return;
        }
        recoveryFailed_ = true;
        std::fprintf(stderr,
            "[Journal] REFUSING TO APPEND: %s is %zu bytes (>= %zu, one whole\n"
            "          record) but no valid record could be read from it.\n"
            "          Every record failing at once is the signature of a\n"
            "          format mismatch, not of corruption: this file was most\n"
            "          likely written by a build with a different\n"
            "          JournalEntry layout. Recovering from it would start the\n"
            "          engine with an EMPTY BOOK, and appending to it would\n"
            "          make it permanently unreadable, so appends are now\n"
            "          refused. Move the file aside and start from a\n"
            "          checkpoint, or replay it with the build that wrote it.\n",
            filePath_.c_str(), bytes, recordBytes());
    }

    // Replay stops at the first record it cannot use: a torn final write, a
    // CRC-bad record, a gap or repeat in the numbers, a term that falls. Bytes past that point are a wall, and
    // appending behind it loses every entry accepted in between on the next
    // boot, without a word (JRN-2).
    //
    // Less than one record past the wall is a torn final write: it holds no
    // record, so it is noted here and cut before the first write (cutTornTail).
    // Anything longer may be a corrupt record with valid ones behind it, which
    // cutting would discard, so that is refused: the bytes are left exactly as
    // they are and the message gives the repair, for an operator to decide.
    void refuseIfBytesPastReplayablePrefix() {
        if (recoveryFailed_) return;   // already refused; do not touch the file
        const size_t validEnd = dataOffset_ + strictPrefixEntries_ * recordBytes();
        const size_t total = bytesOnDisk();
        if (total <= validEnd) {
            return;
        }
        const size_t extra = total - validEnd;
        if (extra < recordBytes()) {
            tornFrom_ = validEnd;
            tornBytes_ = extra;
            return;
        }
        recoveryFailed_ = true;
        std::fprintf(stderr,
            "[Journal] REFUSING TO APPEND: %s has %zu byte(s) after its last replayable\n"
            "          record (%zu record(s), ending at byte %zu). Replay stops there, so\n"
            "          anything appended behind them would be lost on the next restart.\n"
            "          At least one whole record: a corrupt record or a gap, possibly with valid\n"
            "          records behind it, which truncating discards.\n"
            "          To keep the %zu replayable record(s) and continue, save a copy and\n"
            "          cut the file at that point:\n"
            "            cp '%s' '%s.damaged' && truncate -s %zu '%s'\n",
            filePath_.c_str(), extra, strictPrefixEntries_, validEnd,
            strictPrefixEntries_, filePath_.c_str(), filePath_.c_str(), validEnd,
            filePath_.c_str());
    }

    uint64_t recoverSequenceFromDisk() {
        auto entries = readEntriesFromPath(filePath_, true, false);
        persistedEntries_.store(entries.size(), std::memory_order_relaxed);

        // How many records a STRICT read would return, computed from the lax
        // read rather than by reading the file a second time — the sequence
        // numbers are already in hand, and this runs in every constructor.
        //
        // By the same rule as readEntriesFromPath's strict mode (LogOrder).
        LogOrder order(covered_);
        size_t strictPrefix = 0;
        while (strictPrefix < entries.size() && order.accept(entries[strictPrefix])) ++strictPrefix;
        strictPrefixEntries_ = strictPrefix;

        // The next record continues both numbers. (Of a file whose strict
        // prefix is not all of it nothing continues: checkRecoverable refuses.)
        const uint64_t last = entries.empty() ? 0 : entries.back().sequenceNumber;
        indexOffset_ = order.at.index - order.sequence;   // may wrap; so does its use
        durableIndex_.store(order.at.index, std::memory_order_release);
        lastTerm_ = order.at.term;
        if (term_ < lastTerm_) term_ = lastTerm_;
        return last;
    }

    // What makes a file replayable: positions from 1 without a gap or a
    // repeat; first the checkpoint's own records, which carry no index; then
    // the log, whose indexes continue from what the header covers, again
    // without a gap or a repeat, in terms that never fall.
    struct LogOrder {
        explicit LogOrder(LogPosition covered) : at(covered) {}
        bool accept(const JournalEntry& e) {
            if (e.sequenceNumber != sequence + 1) return false;
            if (e.logIndex == 0) {
                if (inLog || e.term != 0) return false;
            } else {
                if (e.logIndex != at.index + 1 || e.term < at.term) return false;
                at = {e.logIndex, e.term};
                inLog = true;
            }
            ++sequence;
            return true;
        }
        LogPosition at;
        uint64_t sequence{0};
        bool inLog{false};
    };

    // How an open file is laid out, from its header. Leaves the position
    // undefined: every caller seeks before reading records.
    struct Framing {
        JournalFileHeader header{};
        size_t headerBytes{0};     // 0: a pre-header file, or one too short for its header
        bool   isV3{true};         // v1-v3 or pre-header: records without term and index
        bool   headerValid{true};  // v4: its CRC checks
        size_t recordBytes() const { return isV3 ? JOURNAL_V3_RECORD_BYTES : sizeof(JournalEntry); }
        LogPosition covered() const {
            return isV3 ? LogPosition{} : LogPosition{header.coveredIndex, header.coveredTerm};
        }
    };

    static Framing framingOf(FILE* f) {
        Framing out;
        JournalFileHeader h{};
        if (std::fseek(f, 0, SEEK_SET) != 0) return out;
        const size_t got = std::fread(&h, 1, sizeof(h), f);
        if (got < JOURNAL_V3_HEADER_BYTES ||
            std::memcmp(h.magic, JOURNAL_MAGIC, sizeof(h.magic)) != 0)
            return out;
        const bool isV3 = h.formatVersion <= JOURNAL_FORMAT_V3;
        if (h.formatVersion == JOURNAL_FORMAT_V4 && got < sizeof(h))
            return out;   // torn in its first write: holds nothing
        out.header = h;
        out.isV3 = isV3;
        out.headerBytes = isV3 ? JOURNAL_V3_HEADER_BYTES : sizeof(h);
        out.headerValid = isV3 ||
            h.headerCrc == computeCRC32(&h, offsetof(JournalFileHeader, headerCrc));
        return out;
    }

    // One record off the disk into the current layout. False when its CRC does
    // not check. A v3 record reads as term 0 with its index its position, and
    // gets the CRC of the layout it is now in.
    static bool decodeRecord(const char* raw, bool isV3, JournalEntry& e) {
        if (!isV3) {
            std::memcpy(&e, raw, sizeof(e));
            return e.checksum == computeCRC32(&e, offsetof(JournalEntry, checksum));
        }
        e = JournalEntry{};
        std::memcpy(&e, raw, JOURNAL_V3_BODY_BYTES);
        uint32_t stored = 0;
        std::memcpy(&stored, raw + JOURNAL_V3_BODY_BYTES, sizeof(stored));
        e.logIndex = e.sequenceNumber;
        const bool valid = stored == computeCRC32(raw, JOURNAL_V3_BODY_BYTES);
        e.checksum = computeCRC32(&e, offsetof(JournalEntry, checksum));
        if (!valid) e.checksum = ~e.checksum;   // still wrong in the new layout
        return valid;
    }

    // Whole records, up to the first one that is short, or CRC-invalid, or
    // (validateSequence) out of order; that record is not returned.
    static std::vector<JournalEntry> readEntriesFromPath(const std::string& path,
                                                         bool validateCRC,
                                                         bool validateSequence) {
        std::vector<JournalEntry> entries;
        FILE* file = std::fopen(path.c_str(), "rb");
        if (!file) {
            return entries;
        }
        // The framing comes off THIS handle, not a second fopen: a rename(2)
        // landing between the two paired the old inode's bytes with the new
        // file's framing, misframed every record and read back as empty — a
        // phantom "the journal is empty" for any reader tailing a journal
        // across a checkpoint.
        const Framing framing = framingOf(file);
        std::fseek(file, static_cast<long>(framing.headerBytes), SEEK_SET);
        // A damaged header cannot say where the log continues from.
        LogOrder order(framing.covered());
        if (validateSequence && !framing.headerValid) {
            std::fclose(file);
            return entries;
        }
        char raw[sizeof(JournalEntry)];
        JournalEntry entry{};
        while (std::fread(raw, framing.recordBytes(), 1, file) == 1) {
            if (!decodeRecord(raw, framing.isV3, entry) && validateCRC) break;
            if (validateSequence && !order.accept(entry)) break;
            entries.push_back(entry);
        }
        std::fclose(file);
        return entries;
    }

    FILE* file_{nullptr};
    std::string filePath_;
    SyncPolicy syncPolicy_{SyncPolicy::GroupCommit};
    size_t batchSize_{64};
    uint64_t sequence_{0};
    // Written by the reaper thread on the async path (durable-write count) and
    // by the writer thread on the sync path / setup — hence atomic. Read by the
    // background checkpoint thread via needsCheckpoint().
    bool recoveryFailed_{false};
    // Records a STRICT read would return: the contiguous-from-1 prefix of what
    // the lax read found. See checkRecoverable().
    size_t strictPrefixEntries_{0};
    // Defaults to NO_SEEDING so a file this build creates is trusted without
    // waiting for the deferred header to be written. The read path overwrites it
    // for any file that already existed.
    uint64_t contentEpoch_{JOURNAL_EPOCH_NO_SEEDING};
    uint32_t fileId_{0};
    // Bytes before the first record: header size, or 0 for a pre-header file.
    size_t dataOffset_{0};
    // A header is owed to this file but not yet written. See establishHeader().
    bool   pendingHeader_{false};
    bool   dirSyncPending_{false};   // created by this journal, directory not yet synced
    size_t writtenUnsynced_{0};      // written under fsync_fail, not yet acked (DA-7)
    // The existing header is v1 or v2; upgradeOldHeader() marks it before a write.
    bool   headerIsOld_{false};
    bool   isV3_{false};             // the file takes v3 records (see JOURNAL_FORMAT_V4)
    LogPosition covered_{};          // what the file's checkpoint covers, from its header
    // logIndex - sequenceNumber of this file's log records (see lastIndex).
    uint64_t indexOffset_{0};
    uint64_t term_{1};               // stamped on every append; see setTerm()
    uint64_t lastTerm_{0};           // of the last entry appended, or covered
    bool   checkpointRecords_{false};  // a replacement being built: its records have no index
    // A torn final write still to cut: tornBytes_ bytes from offset tornFrom_.
    // See cutTornTail().
    size_t tornFrom_{0};
    size_t tornBytes_{0};

    // Bytes of whole entries on disk. See bytesOnDisk().
    std::atomic<size_t> bytesOnDisk_{0};
    std::atomic<size_t> persistedEntries_{0};
    std::atomic<uint64_t> durableIndex_{0};   // see durableIndex()
    std::mutex gateMu_;                       // held while the gate runs
    std::function<bool(uint64_t)> rewriteGate_;
    std::mutex wakeMu_;
    std::function<void()> durableWake_;       // see setDurableWake()
    // Set by halt(), on the writer or the io_uring reaper; never cleared.
    std::atomic<bool>   halted_{false};
    int openErrno_{0};   // why file_ is null
    uint64_t            lastTimestamp_{0};   // see lastTimestamp()
    uint64_t            entriesAppended_{0};
    std::vector<JournalEntry> batch_;
    bool commitOnlyWhenAsked_{false};
    // The sync begun and not yet settled (beginSync). Under the append lock;
    // runSync() reads the first two, which no one changes until it has ended.
    int    syncingFd_{-1};
    bool   syncWanted_{true};        // false: the fsync_fail fault skips it
    size_t syncingEntries_{0};       // the front of batch_ it covers; 0: none
    size_t syncingFrom_{0};          // the file's size before them
    mutable std::mutex syncMu_;      // the four below; never held over I/O
    mutable std::condition_variable syncDone_;
    bool     syncRunning_{false};
    bool     syncOk_{false};
    int      syncErr_{0};
    uint64_t syncsRun_{0};
    // CONTRACT: onDurable_ fires on the reaper thread — must be lock-free and
    // must not touch OrderBook state.
    //
    // On the async io_uring path finalizeChain() invokes onDurable_ from the
    // reaper thread, concurrently with the matching thread that owns and mutates
    // the OrderBook. A callback that grabbed a lock the matching thread also
    // holds, or that read/wrote OrderBook state without external synchronization,
    // would either stall the durability reaper or race the matching thread. On
    // the synchronous path it fires inline on the writer thread, but the same
    // discipline is required so a single callback body is safe under both paths.
    std::function<void(size_t)> onDurable_;
    size_t maxSizeMb_{0};
    // Records in the replacement the last prepareRewrite() built.
    uint64_t preparedRecords_{0};
    uint64_t preparedCovers_{0};     // and the log index it covers
    // In steady_clock ticks, the unit of JournalEntry::timestamp. See
    // setMaxCommitDelay().
    uint64_t maxCommitDelay_{static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            kDefaultMaxCommitDelay).count())};

#if defined(__linux__) && defined(OB_HAVE_LIBURING)
    // Per-Journal io_uring ring. Depth 8 is ample — the async path keeps a
    // single durability chain outstanding (2 linked SQEs) plus the shutdown
    // NOP. The writer thread is the sole submitter; the reaper thread is the
    // sole completion consumer, so the ring itself needs no locking.
    static constexpr unsigned kRingDepth = 8;
    mutable struct io_uring ring_{};
    bool useIoUring_{false};

    // ── Async ack machinery (Hazards A–D) ──
    // One durability chain (write → fdatasync) in flight at a time. A chain's
    // entries are copied into a free Inflight slot before submission; the slot
    // owns those bytes until BOTH CQEs are reaped, so the SQE buffer never
    // dangles. Only the reaper thread frees a slot.
    static constexpr unsigned kInflightDepth = 8;
    static constexpr uint64_t kStopUserData = ~uint64_t{0};  // NOP shutdown token
    struct Inflight {
        std::vector<JournalEntry> buf;   // copy submitted in this chain
        uint64_t firstSeq{0};            // sequenceNumber of buf.front()
        uint32_t count{0};               // entries submitted
        uint64_t lastIndex{0};           // log index of the last of them
        size_t   startBytes{0};          // file size before this chain: a failure cuts back to it
        int32_t  writeRes{INT32_MIN};    // write CQE res (bytes, or -errno)
        int32_t  fsyncRes{INT32_MIN};    // fdatasync CQE res (0, or -errno)
        int      submitErr{0};           // errno when io_uring_submit refused part of the chain
        uint16_t pendingCqes{0};         // CQEs still to reap for this chain
        bool     wantAck{true};          // false when fsync_fail fault armed
        bool     active{false};          // slot occupied
    };
    std::array<Inflight, kInflightDepth> inflight_{};
    uint32_t nextSlot_{0};               // round-robin slot cursor (writer)
    uint32_t inflightCount_{0};          // chains in flight (0 or 1)
    uint32_t pendingRewind_{0};          // a failed chain's count, to give back
    std::vector<JournalEntry> requeue_;  // a failed chain's entries, writer re-holds
    std::mutex ringMu_;                  // guards inflight_/inflightCount_/requeue_
    std::condition_variable chainDone_;  // signalled when inflightCount_ hits 0
    std::thread reaper_;
    std::atomic<bool> reaperStop_{false};
#endif
};

} // namespace OrderMatcher
