#pragma once

#include "OrderBook.h"
#include <string>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <type_traits>

// POSIX shared memory
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace OrderMatcher {

// Shared memory layout for market data feed.
// Publisher writes, subscribers mmap and read.
// Lock-free via sequence numbers: subscriber spins on sequence to detect new entries.
//
// Each slot is a seqlock. ShmEntry::sequence is the lock word: the writer sets
// it to SLOT_WRITING, writes the payload, then stores the entry's sequence. A
// reader accepts a slot only if it reads the sequence it wants both before and
// after copying the payload, so a writer that laps it mid-copy can't hand it
// half of one update and half of the next. Payload words are atomics — the
// copy races the writer by design, and a plain memcpy would be a data race
// (and a TSan report) on every lap — stored with release and loaded with
// acquire, so a reader that sees any new word also sees SLOT_WRITING when it
// re-reads the lock word. That ordering is usually written with two fences;
// GCC's ThreadSanitizer does not model fences and refuses them (-Werror=tsan),
// and on x86 these orderings cost nothing over relaxed. Entries go in and out
// of the word buffers by memcpy: reading or writing a ShmEntry through a
// uint64_t* breaks strict aliasing, and GCC at -O2 took the fields as never
// written (-Wmaybe-uninitialized).
//
// ShmHeader::epoch names the publisher session: its start time in ns, set by
// start(), and 0 once stop() has run. A subscriber remembers the epoch it
// connected to; when it changes, poll() returns Reset rather than waiting
// forever on a ring that a restarted publisher rewound to 0 (or that a
// stopped one unlinked). The field sits in the header's existing padding, so
// the layout and VERSION are unchanged; a v1 publisher leaves it 0.

struct ShmHeader {
    static constexpr uint32_t MAGIC = 0x4D444658; // "MDFX"
    static constexpr uint32_t VERSION = 1;
    static constexpr uint32_t MIN_READABLE_VERSION = 1;

    uint32_t magic;
    uint32_t version;
    uint32_t entrySize;      // sizeof(ShmEntry)
    uint32_t capacity;       // number of entries in ring
    std::atomic<uint64_t> epoch;                  // publisher session; 0 = stopped
    alignas(64) std::atomic<uint64_t> writeSeq;  // next sequence to write
    char padding[64 - sizeof(std::atomic<uint64_t>)];
};
static_assert(offsetof(ShmHeader, epoch) == 16 && offsetof(ShmHeader, writeSeq) == 64 &&
              sizeof(ShmHeader) == 128, "the header is shared with other processes");

struct ShmEntry {
    enum class Type : uint8_t {
        IncrementalUpdate = 1,
        Snapshot = 2
    };

    uint64_t sequence;         // monotonic sequence number
    Type type;
    uint8_t padding1[7];

    // For incremental updates
    MarketDataUpdate update;

    // For snapshots (top 5 levels)
    static constexpr size_t MAX_DEPTH = 5;
    SymbolId symbolId;
    Price lastTradePrice;
    Quantity lastTradeQty;
    uint64_t timestamp;
    uint32_t bidCount;
    uint32_t askCount;
    PriceLevel bidLevels[MAX_DEPTH];
    PriceLevel askLevels[MAX_DEPTH];
};

namespace shm_detail {
// Never a real sequence: the slot is being rewritten.
inline constexpr uint64_t SLOT_WRITING = ~uint64_t{0};
inline constexpr size_t ENTRY_WORDS = sizeof(ShmEntry) / sizeof(uint64_t);
static_assert(sizeof(ShmEntry) % sizeof(uint64_t) == 0 && alignof(ShmEntry) >= alignof(uint64_t),
              "the seqlock copies ShmEntry as whole 64-bit words");
static_assert(offsetof(ShmEntry, sequence) == 0, "the lock word is the first word");
static_assert(std::is_trivially_copyable_v<ShmEntry>, "entries are memcpy'd to and from words");

inline std::atomic_ref<uint64_t> word(const void* base, size_t i) {
    return std::atomic_ref<uint64_t>(
        const_cast<uint64_t*>(static_cast<const uint64_t*>(base))[i]);
}
} // namespace shm_detail

class MarketDataPublisher {
public:
    explicit MarketDataPublisher(const std::string& name, size_t capacity = 4096)
        : shmName_("/" + name), capacity_(capacity), shmFd_(-1), shmPtr_(nullptr), shmSize_(0) {}

    ~MarketDataPublisher() {
        stop();
    }

    // Disallow copy
    MarketDataPublisher(const MarketDataPublisher&) = delete;
    MarketDataPublisher& operator=(const MarketDataPublisher&) = delete;

    bool start() {
        shmSize_ = sizeof(ShmHeader) + capacity_ * sizeof(ShmEntry);

        // Create or open shared memory. Owner writes, group reads, others
        // nothing: whoever can write the segment can show subscribers any book.
        // The mode applies only when shm_open creates the segment, so one left
        // by an older build (0666) or created first by another user kept its
        // own: openOwnSegment() refuses the second and replaces the first.
        struct stat st{};
        shmFd_ = openOwnSegment(st);
        if (shmFd_ < 0) return false;

        // A publisher that crashed leaves its segment behind. Grow it only if
        // it is too small: macOS refuses a second ftruncate of a shm object
        // (EINVAL) and reports its size rounded up to a page, so truncating
        // unconditionally meant a restarted publisher could never start there.
        if (static_cast<size_t>(st.st_size) < shmSize_ &&
            ftruncate(shmFd_, static_cast<off_t>(shmSize_)) != 0) {
            close(shmFd_);
            shmFd_ = -1;
            return false;
        }

        shmPtr_ = mmap(nullptr, shmSize_, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd_, 0);
        if (shmPtr_ == MAP_FAILED) {
            close(shmFd_);
            shmFd_ = -1;
            shmPtr_ = nullptr;
            return false;
        }

        // Initialize header. On a reused segment, epoch goes to 0 first, so a
        // subscriber of the old session is told before the ring rewinds, and
        // the new epoch goes in last, so one that connects and reads it also
        // sees writeSeq == 0.
        auto* header = getHeader();
        header->epoch.store(0, std::memory_order_release);
        header->magic = ShmHeader::MAGIC;
        header->version = ShmHeader::VERSION;
        header->entrySize = sizeof(ShmEntry);
        header->capacity = static_cast<uint32_t>(capacity_);
        header->writeSeq.store(0, std::memory_order_release);
        header->epoch.store(newEpoch(), std::memory_order_release);

        nextSeq_ = 0;
        running_ = true;
        return true;
    }

    void stop() {
        running_ = false;
        if (shmPtr_ && shmPtr_ != MAP_FAILED) {
            getHeader()->epoch.store(0, std::memory_order_release);
            munmap(shmPtr_, shmSize_);
            shmPtr_ = nullptr;
        }
        if (shmFd_ >= 0) {
            close(shmFd_);
            shmFd_ = -1;
        }
        shm_unlink(shmName_.c_str());
    }

    // Publish an incremental market data update for `symbol`'s book (the
    // entry's symbolId; MarketDataUpdate itself names no book). Single writer:
    // see nextSeq_.
    void publishUpdate(const MarketDataUpdate& update, SymbolId symbol = 0) {
        if (!running_.load(std::memory_order_relaxed)) return;

        ShmEntry entry{};
        entry.type = ShmEntry::Type::IncrementalUpdate;
        entry.update = update;
        entry.symbolId = symbol;
        commit(entry);
    }

    // Publish a full L2 snapshot
    void publishSnapshot(const MarketDataSnapshot& snap) {
        if (!running_.load(std::memory_order_relaxed)) return;

        ShmEntry entry{};
        entry.type = ShmEntry::Type::Snapshot;
        entry.symbolId = snap.symbolId;
        entry.lastTradePrice = snap.lastTradePrice;
        entry.lastTradeQty = snap.lastTradeQty;
        entry.timestamp = snap.timestamp;

        size_t bidCount = std::min(static_cast<size_t>(snap.bidCount), ShmEntry::MAX_DEPTH);
        size_t askCount = std::min(static_cast<size_t>(snap.askCount), ShmEntry::MAX_DEPTH);
        entry.bidCount = static_cast<uint32_t>(bidCount);
        entry.askCount = static_cast<uint32_t>(askCount);

        for (size_t i = 0; i < bidCount; ++i)
            entry.bidLevels[i] = snap.bids[i];
        for (size_t i = 0; i < askCount; ++i)
            entry.askLevels[i] = snap.asks[i];

        commit(entry);
    }

    // Republish one book from a snapshot of its displayed orders, after the
    // gateway lost some of its updates (TcpGateway delivers it in order, built
    // from durable state only): a Snapshot entry with the best MAX_DEPTH levels
    // a side, which a reader takes as the symbol's whole book, then an Add
    // entry for every deeper level. Neither carries a last trade or a book
    // sequence number (both 0): the event has none.
    void publishBook(const BookSnapshotEvent& snap) {
        if (!running_.load(std::memory_order_relaxed)) return;
        std::map<Price, PriceLevel, std::greater<>> bids;
        std::map<Price, PriceLevel> asks;
        for (const BookSnapshotEvent::Entry& o : snap.orders) {
            PriceLevel& l = o.side == Side::Buy ? bids[o.price] : asks[o.price];
            l.price = o.price;
            l.totalQuantity += o.displayed;
            ++l.orderCount;
        }
        ShmEntry entry{};
        entry.type = ShmEntry::Type::Snapshot;
        entry.symbolId = snap.symbolId;
        entry.timestamp = snap.timestamp;
        for (const auto& [px, level] : bids) {
            if (entry.bidCount == ShmEntry::MAX_DEPTH) break;
            entry.bidLevels[entry.bidCount++] = level;
        }
        for (const auto& [px, level] : asks) {
            if (entry.askCount == ShmEntry::MAX_DEPTH) break;
            entry.askLevels[entry.askCount++] = level;
        }
        commit(entry);
        publishDeeper(bids, Side::Buy, snap);
        publishDeeper(asks, Side::Sell, snap);
    }

    // Hook into OrderBook via EventListener interface: one per book, so every
    // entry names its symbol. The listeners of one publisher share its lock,
    // which keeps the ring single-writer whatever thread calls.
    struct MdListener : EventListener {
        MarketDataPublisher* pub;
        SymbolId symbol;
        MdListener(MarketDataPublisher* p, SymbolId s) : pub(p), symbol(s) {}
        void onMarketData(const MarketDataUpdate& u) override {
            const std::lock_guard<std::mutex> lock(pub->listenerMu_);
            pub->publishUpdate(u, symbol);
        }
        void onBookSnapshot(const BookSnapshotEvent& s) override {
            const std::lock_guard<std::mutex> lock(pub->listenerMu_);
            pub->publishBook(s);
        }
    };

    // Create and return a listener that publishes `symbol`'s market data to
    // shared memory. Caller must keep the returned listener alive and pass it
    // to that symbol's OrderBook::setEventListener().
    std::unique_ptr<MdListener> createListener(SymbolId symbol) {
        return std::make_unique<MdListener>(this, symbol);
    }

    uint64_t getSequence() const {
        if (!running_) return 0;
        return getHeader()->writeSeq.load(std::memory_order_acquire);
    }

    const std::string& shmName() const { return shmName_; }
    bool isRunning() const { return running_; }

private:
    // publishBook's levels past the Snapshot entry's MAX_DEPTH, as Adds.
    template <typename Levels>
    void publishDeeper(const Levels& levels, Side side, const BookSnapshotEvent& snap) {
        size_t rank = 0;
        for (const auto& [px, level] : levels) {
            if (rank++ < ShmEntry::MAX_DEPTH) continue;
            MarketDataUpdate u{};
            u.action = MarketDataUpdate::Action::Add;
            u.side = side;
            u.level = level;
            u.timestamp = snap.timestamp;
            publishUpdate(u, snap.symbolId);
        }
    }

    // Seqlock write of the next entry (see the layout comment).
    void commit(const ShmEntry& entry) {
        auto* header = getHeader();
        const uint64_t seq = nextSeq_++;
        ShmEntry* slot = getEntry(seq);

        uint64_t src[shm_detail::ENTRY_WORDS];
        std::memcpy(src, &entry, sizeof(src));
        shm_detail::word(slot, 0).store(shm_detail::SLOT_WRITING, std::memory_order_relaxed);
        for (size_t i = 1; i < shm_detail::ENTRY_WORDS; ++i)
            shm_detail::word(slot, i).store(src[i], std::memory_order_release);
        shm_detail::word(slot, 0).store(seq, std::memory_order_release);

        header->writeSeq.store(seq + 1, std::memory_order_release);
    }

    // The segment, mode 0640 and owned by this user, or -1. `st` describes it.
    // An existing one with another mode is chmodded, or — on macOS, which
    // refuses fchmod on shm objects (EINVAL) — unlinked and created afresh.
    int openOwnSegment(struct stat& st) const {
        int fd = shm_open(shmName_.c_str(), O_CREAT | O_RDWR, 0640);
        if (fd < 0) return -1;
        if (fstat(fd, &st) != 0 || st.st_uid != geteuid()) {
            close(fd);
            return -1;
        }
        if ((st.st_mode & 0777) == 0640 || fchmod(fd, 0640) == 0) return fd;
        close(fd);
        shm_unlink(shmName_.c_str());
        fd = shm_open(shmName_.c_str(), O_CREAT | O_EXCL | O_RDWR, 0640);
        if (fd >= 0 && fstat(fd, &st) != 0) {
            close(fd);
            return -1;
        }
        return fd;
    }

    static uint64_t newEpoch() {
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return ns > 0 ? static_cast<uint64_t>(ns) : 1;
    }

    ShmHeader* getHeader() const {
        return static_cast<ShmHeader*>(shmPtr_);
    }

    ShmEntry* getEntry(uint64_t seq) const {
        size_t idx = seq % capacity_;
        auto* base = static_cast<char*>(shmPtr_) + sizeof(ShmHeader);
        return reinterpret_cast<ShmEntry*>(base + idx * sizeof(ShmEntry));
    }

    std::string shmName_;
    size_t capacity_;
    int shmFd_;
    void* shmPtr_;
    size_t shmSize_;
    // The ring has ONE writer: every publish must come from the same thread, or
    // from threads handing off with a happens-before edge. Two writers would
    // claim the same slot and lose an entry with no gap a subscriber can see.
    // nextSeq_ is a plain field on purpose — the slot and header accesses are
    // atomics, so this is what makes a second writer a data race that
    // ThreadSanitizer reports.
    uint64_t nextSeq_{0};
    // Atomic so isRunning()/getSequence() may be asked from any thread. It does
    // not make stop() safe against a concurrent publish: stop the writer first.
    std::atomic<bool> running_{false};
    std::mutex listenerMu_;  // MdListener's: one writer at a time
};

// What MarketDataSubscriber::poll found. `out` is written only for Entry.
enum class PollResult : uint8_t {
    Empty,  // nothing new yet
    Entry,  // `out` holds the next entry
    Gap,    // the publisher lapped us and entries are lost; readSequence()
            // jumped to the oldest one left. Resync the book from a snapshot.
    Reset,  // the publisher restarted or stopped (its epoch changed). The
            // subscriber has disconnected: connect() again, then resync.
};

// Subscriber: read-only access to shared memory market data feed.
// Runs in a separate process; maps the same shared memory segment.

class MarketDataSubscriber {
public:
    explicit MarketDataSubscriber(const std::string& name)
        : shmName_("/" + name), shmFd_(-1), shmPtr_(nullptr), shmSize_(0), readSeq_(0) {}

    ~MarketDataSubscriber() {
        disconnect();
    }

    MarketDataSubscriber(const MarketDataSubscriber&) = delete;
    MarketDataSubscriber& operator=(const MarketDataSubscriber&) = delete;

    bool connect() {
        shmFd_ = shm_open(shmName_.c_str(), O_RDONLY, 0);
        if (shmFd_ < 0) return false;

        // Get size
        struct stat st;
        if (fstat(shmFd_, &st) != 0) {
            close(shmFd_);
            shmFd_ = -1;
            return false;
        }
        shmSize_ = static_cast<size_t>(st.st_size);

        shmPtr_ = mmap(nullptr, shmSize_, PROT_READ, MAP_SHARED, shmFd_, 0);
        if (shmPtr_ == MAP_FAILED) {
            close(shmFd_);
            shmFd_ = -1;
            shmPtr_ = nullptr;
            return false;
        }

        // Validate header. The feed is prefix-compatible: a newer publisher
        // may append fields to ShmEntry and advertise a larger entrySize, but
        // existing subscribers only read the prefix they understand.
        auto* header = getHeader();
        if (shmSize_ < sizeof(ShmHeader) ||
            header->magic != ShmHeader::MAGIC ||
            header->version < ShmHeader::MIN_READABLE_VERSION ||
            header->version > ShmHeader::VERSION ||
            header->entrySize < sizeof(ShmEntry) ||
            header->capacity == 0) {
            disconnect();
            return false;
        }

        capacity_ = header->capacity;
        entrySize_ = header->entrySize;
        epoch_ = header->epoch.load(std::memory_order_acquire);
        readSeq_ = 0;
        size_t requiredSize = sizeof(ShmHeader) + capacity_ * entrySize_;
        if (shmSize_ < requiredSize) {
            disconnect();
            return false;
        }
        return true;
    }

    void disconnect() {
        if (shmPtr_ && shmPtr_ != MAP_FAILED) {
            munmap(const_cast<void*>(shmPtr_), shmSize_);
            shmPtr_ = nullptr;
        }
        if (shmFd_ >= 0) {
            close(shmFd_);
            shmFd_ = -1;
        }
    }

    // Poll for the next entry; see PollResult.
    PollResult poll(ShmEntry& out) {
        if (!shmPtr_) return PollResult::Empty;

        auto* header = getHeader();
        if (header->epoch.load(std::memory_order_acquire) != epoch_) return reset();

        uint64_t writeSeq = header->writeSeq.load(std::memory_order_acquire);
        if (readSeq_ >= writeSeq) return PollResult::Empty;

        if (writeSeq - readSeq_ > capacity_) {
            readSeq_ = writeSeq - capacity_; // oldest still in the ring
            return PollResult::Gap;
        }

        // Seqlock read: the slot must hold readSeq_ before and after the copy.
        const ShmEntry* slot = getEntry(readSeq_);
        if (shm_detail::word(slot, 0).load(std::memory_order_acquire) == readSeq_) {
            uint64_t words[shm_detail::ENTRY_WORDS];
            for (size_t i = 0; i < shm_detail::ENTRY_WORDS; ++i)
                words[i] = shm_detail::word(slot, i).load(std::memory_order_acquire);
            if (shm_detail::word(slot, 0).load(std::memory_order_relaxed) == readSeq_) {
                // A restarted publisher may have rewritten this slot with the
                // same sequence; its new epoch is visible by now if so.
                if (header->epoch.load(std::memory_order_relaxed) != epoch_) return reset();
                std::memcpy(&out, words, sizeof(words));
                out.sequence = readSeq_;
                readSeq_++;
                return PollResult::Entry;
            }
        }

        // The writer lapped us while we read: readSeq_ is gone.
        writeSeq = header->writeSeq.load(std::memory_order_acquire);
        readSeq_ = std::max(readSeq_ + 1, writeSeq > capacity_ ? writeSeq - capacity_ : 0);
        return PollResult::Gap;
    }

    uint64_t readSequence() const { return readSeq_; }
    void setReadSequence(uint64_t seq) { readSeq_ = seq; }

    uint64_t gapCount() const {
        if (!shmPtr_) return 0;
        uint64_t writeSeq = getHeader()->writeSeq.load(std::memory_order_acquire);
        return (writeSeq > readSeq_) ? (writeSeq - readSeq_) : 0;
    }

private:
    PollResult reset() {
        disconnect();
        return PollResult::Reset;
    }

    const ShmHeader* getHeader() const {
        return static_cast<const ShmHeader*>(shmPtr_);
    }

    const ShmEntry* getEntry(uint64_t seq) const {
        size_t idx = seq % capacity_;
        auto* base = static_cast<const char*>(shmPtr_) + sizeof(ShmHeader);
        return reinterpret_cast<const ShmEntry*>(base + idx * entrySize_);
    }

    std::string shmName_;
    int shmFd_;
    const void* shmPtr_;
    size_t shmSize_;
    size_t capacity_{0};
    size_t entrySize_{0};
    uint64_t epoch_{0};
    uint64_t readSeq_;
};

} // namespace OrderMatcher
