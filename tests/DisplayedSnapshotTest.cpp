// DisplayedSnapshotTest — OrderBook::displayedSnapshot() is the displayed book
// as a BookSnapshotEvent: what a feed that lost events rebuilds from, and what
// one starting on a non-empty book starts from.
//
// WHAT IS PINNED. Displayed orders only (a hidden order never, an iceberg at
// its current slice, a parked stop never), bids then asks, each side best
// price first and in time priority within a level — the walk of
// forEachDisplayedOrder — with the book's symbol and trading state. The
// locking form equals the lock-free one taken under the book's lock.

#include "OrderBook.h"

#include <cassert>
#include <cstdio>
#include <variant>
#include <vector>

using namespace OrderMatcher;

namespace {

bool accepted(const AddOrderResult& r) { return std::holds_alternative<OrderId>(r); }

using Entry = BookSnapshotEvent::Entry;

bool same(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].orderId != b[i].orderId || a[i].side != b[i].side ||
            a[i].price != b[i].price || a[i].displayed != b[i].displayed)
            return false;
    }
    return true;
}

void snapshotIsTheDisplayedBook() {
    OrderBook book(9);
    // Bids: 100 holds orders 1 then 3 (time priority), 101 holds 2 (best).
    assert(accepted(book.addOrder(1, 1, Side::Buy, 100, 10, OrderType::Limit)));
    assert(accepted(book.addOrder(2, 1, Side::Buy, 101, 20, OrderType::Limit)));
    assert(accepted(book.addOrder(3, 2, Side::Buy, 100, 30, OrderType::Limit)));
    // Hidden at the best bid: never displayed.
    assert(accepted(book.addOrder(4, 2, Side::Buy, 101, 40, OrderType::Limit, 0, 0,
                                  TimeInForce::GTC, 0, 0, PegType::None, 0, 0, 0,
                                  /*hidden=*/true)));
    // Asks: an iceberg showing 5 of 50 at 105, then a plain order at 104 (best).
    assert(accepted(book.addOrder(5, 3, Side::Sell, 105, 50, OrderType::Iceberg, 0,
                                  /*displayQty=*/5)));
    assert(accepted(book.addOrder(6, 3, Side::Sell, 104, 7, OrderType::Limit)));
    // A parked stop is not on the book.
    assert(accepted(book.addOrder(7, 4, Side::Sell, 0, 9, OrderType::Stop, /*stopPrice=*/90)));
    assert(book.setTradingState(TradingState::Halted));

    const BookSnapshotEvent snap = book.displayedSnapshot();
    assert(snap.symbolId == 9);
    assert(snap.state == TradingState::Halted);
    assert(snap.timestamp != 0);
    const std::vector<Entry> expected = {
        {2, Side::Buy, 101, 20},
        {1, Side::Buy, 100, 10},
        {3, Side::Buy, 100, 30},
        {6, Side::Sell, 104, 7},
        {5, Side::Sell, 105, 5},
    };
    assert(same(snap.orders, expected) &&
           "the snapshot is not the displayed book in forEachDisplayedOrder's order");

    BookSnapshotEvent locked;
    book.withBookLock([&] { locked = book.displayedSnapshotLocked(); });
    assert(same(locked.orders, snap.orders) && locked.state == snap.state &&
           locked.symbolId == snap.symbolId);

    const BookSnapshotEvent empty = OrderBook(4).displayedSnapshot();
    assert(empty.symbolId == 4 && empty.orders.empty() &&
           empty.state == TradingState::Continuous);
    std::puts("  the snapshot is the displayed book, in feed order");
}

}  // namespace

int main() {
    snapshotIsTheDisplayedBook();
    std::puts("DisplayedSnapshotTest passed");
    return 0;
}
