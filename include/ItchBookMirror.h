#pragma once

// ItchBookMirror — the displayed books a subscriber that saw every message the
// feed sent would hold, built only from those messages (MD-9: nothing here
// reads the live book, which can be ahead of what the feed has published).
// ItchVenueFeed applies each message it sends, with the sequence number that
// message was given; the snapshot service (ItchSnapshotService.h) copies the
// result for a late joiner.
//
// Per stock locate it keeps the last 'R' and 'H' verbatim and the resting
// orders in the order the wire implies, as the 'A' that would announce each
// one now:
//   'A'            joins the back (an 'A' for a ref already held replaces it)
//   'E' 'C' 'X'    reduce the shares in place: the order keeps its place
//   'D'            removes the order
//   'U'            removes the original; the replacement is a new order at the
//                  back (ITCH 5.0 Order Replace, 35 bytes)
//   'S' resync     at a security's locate clears that locate's orders (its 'R'
//                  and 'H' stay; what follows the marker rebuilds the orders)
//   'S' 'O'        at locate 0 (start of messages) clears every locate
//   'S' other      at locate 0: the last one is kept, where the day stands
// An order whose shares reach zero leaves the displayed book at once; the 'D'
// the feed sends after it then finds nothing, which is not an error. Within a
// price level, the relative order of the kept orders is time priority, so
// re-announcing them in kept order rebuilds every level's queue.
//
// A message for an order the mirror does not hold, or a reduction past the
// displayed shares, is the feed's own drift: the mirror ignores the first and
// clamps the second at zero rather than throw on the publishing thread.
//
// Threading: apply() on the publishing thread, capture() on any. One mutex,
// taken per message by apply() and for a copy by capture(): a snapshot stalls
// the publisher for one copy of the books, never for a send.
// ponytail: std::list + unordered_map, two allocations per resting order;
// pool the nodes if the event thread's per-message cost ever matters.

#include "ItchProtocol.h"
#include "WireBytes.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace OrderMatcher {

constexpr uint8_t ITCH_MT_ORDER_REPLACE   = 'U';
constexpr size_t  ITCH_SIZE_ORDER_REPLACE = 35;

class ItchBookMirror {
public:
    using AddFrame = std::array<uint8_t, ITCH_SIZE_ADD_ORDER>;

    struct LocateImage {
        uint16_t              locate = 0;
        std::string           directory;  // last 'R', verbatim; empty if none
        std::string           state;      // last 'H', verbatim; empty if none
        std::vector<AddFrame> orders;     // an 'A' per resting order, priority order
    };
    struct Image {
        uint64_t                 nextSeq = 1;  // first live sequence not in the image
        std::string              day;          // last venue-wide 'S' since 'S' 'O', verbatim
        std::vector<LocateImage> locates;      // ascending locate
    };

    // A new engine life: no books, and `nextSeq` is the first number the feed
    // will send.
    void reset(uint64_t nextSeq) {
        const std::lock_guard<std::mutex> lock(mu_);
        books_.clear();
        day_.clear();
        next_ = nextSeq;
    }

    // One ITCH message the feed sent as sequence `seq`.
    void apply(uint64_t seq, const uint8_t* p, size_t len) {
        const std::lock_guard<std::mutex> lock(mu_);
        next_ = seq + 1;
        if (len < ITCH_SIZE_SYSTEM_EVENT) return;
        const uint16_t locate = readU16BE(p + 1);
        switch (p[0]) {
        case ITCH_MT_SYSTEM_EVENT:
            if (locate == 0 && p[11] == static_cast<uint8_t>(ITCH_SE_START_OF_MESSAGES)) {
                books_.clear();
                day_.clear();
            } else if (locate == 0) {
                day_.assign(reinterpret_cast<const char*>(p), ITCH_SIZE_SYSTEM_EVENT);
            } else if (p[11] == static_cast<uint8_t>(ITCH_SE_RESYNC)) {
                Book& b = books_[locate];
                b.orders.clear();
                b.byRef.clear();
            }
            return;
        case ITCH_MT_STOCK_DIRECTORY:
            if (len >= ITCH_SIZE_STOCK_DIRECTORY)
                books_[locate].directory.assign(reinterpret_cast<const char*>(p), ITCH_SIZE_STOCK_DIRECTORY);
            return;
        case ITCH_MT_TRADING_ACTION:
            if (len >= ITCH_SIZE_TRADING_ACTION)
                books_[locate].state.assign(reinterpret_cast<const char*>(p), ITCH_SIZE_TRADING_ACTION);
            return;
        case ITCH_MT_ADD_ORDER:
            if (len >= ITCH_SIZE_ADD_ORDER) {
                AddFrame f;
                std::memcpy(f.data(), p, f.size());
                add(books_[locate], f);
            }
            return;
        case ITCH_MT_ORDER_EXECUTED:
        case ITCH_MT_ORDER_EXECUTED_PX:
        case ITCH_MT_ORDER_CANCEL:  // all three carry the shares at offset 19
            if (len >= ITCH_SIZE_ORDER_CANCEL) reduce(locate, readU64BE(p + 11), readU32BE(p + 19));
            return;
        case ITCH_MT_ORDER_DELETE:
            if (len >= ITCH_SIZE_ORDER_DELETE) remove(locate, readU64BE(p + 11));
            return;
        case ITCH_MT_ORDER_REPLACE:
            if (len >= ITCH_SIZE_ORDER_REPLACE) replace(locate, p);
            return;
        default:  // 'P', 'Q' and the rest carry no displayed-book state
            return;
        }
    }

    // The books and the cut, copied under the lock.
    Image capture() const {
        const std::lock_guard<std::mutex> lock(mu_);
        Image img;
        img.nextSeq = next_;
        img.day = day_;
        img.locates.reserve(books_.size());
        for (const auto& [locate, b] : books_) {
            img.locates.push_back({locate, b.directory, b.state,
                                   std::vector<AddFrame>(b.orders.begin(), b.orders.end())});
        }
        return img;
    }

    uint64_t nextSequence() const {
        const std::lock_guard<std::mutex> lock(mu_);
        return next_;
    }

private:
    struct Book {
        std::string         directory;
        std::string         state;
        std::list<AddFrame> orders;  // arrival order
        std::unordered_map<uint64_t, std::list<AddFrame>::iterator> byRef;
    };

    static uint64_t refOf(const AddFrame& f) { return readU64BE(f.data() + 11); }
    static uint32_t sharesOf(const AddFrame& f) { return readU32BE(f.data() + 20); }

    static void add(Book& b, const AddFrame& f) {
        erase(b, refOf(f));
        if (sharesOf(f) == 0) return;  // nothing displayed
        b.orders.push_back(f);
        b.byRef[refOf(f)] = std::prev(b.orders.end());
    }

    static void erase(Book& b, uint64_t ref) {
        const auto it = b.byRef.find(ref);
        if (it == b.byRef.end()) return;
        b.orders.erase(it->second);
        b.byRef.erase(it);
    }

    void reduce(uint16_t locate, uint64_t ref, uint32_t shares) {
        const auto book = books_.find(locate);
        if (book == books_.end()) return;
        const auto it = book->second.byRef.find(ref);
        if (it == book->second.byRef.end()) return;
        AddFrame& f = *it->second;
        const uint32_t held = sharesOf(f);
        const uint32_t left = shares >= held ? 0 : held - shares;
        if (left == 0) {
            erase(book->second, ref);
            return;
        }
        writeU32BE(f.data() + 20, left);
    }

    void remove(uint16_t locate, uint64_t ref) {
        const auto book = books_.find(locate);
        if (book != books_.end()) erase(book->second, ref);
    }

    // 'U': original ref at 11, new ref at 19, shares at 27, price at 31. The
    // replacement keeps the original's side and stock and takes the 'U''s
    // tracking number and timestamp.
    void replace(uint16_t locate, const uint8_t* p) {
        const auto book = books_.find(locate);
        if (book == books_.end()) return;
        const auto it = book->second.byRef.find(readU64BE(p + 11));
        if (it == book->second.byRef.end()) return;
        AddFrame f = *it->second;
        std::memcpy(f.data() + 3, p + 3, 8);              // tracking number, timestamp
        writeU64BE(f.data() + 11, readU64BE(p + 19));     // new ref
        writeU32BE(f.data() + 20, readU32BE(p + 27));     // shares
        writeU32BE(f.data() + 32, readU32BE(p + 31));     // price
        erase(book->second, readU64BE(p + 11));
        add(book->second, f);
    }

    mutable std::mutex       mu_;
    uint64_t                 next_ = 1;
    std::string              day_;
    std::map<uint16_t, Book> books_;
};

}  // namespace OrderMatcher
