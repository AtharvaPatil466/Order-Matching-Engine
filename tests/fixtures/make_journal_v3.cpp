// Writes tests/fixtures/journal_v3.wal, a journal in format v3 for
// JournalFormatV4Test. The file must come from the real v3 code, so this is not
// part of the build: compile it against commit 7f302d9, the last one that
// writes v3, and run it with the output path. A build that writes a later
// format makes a file the test rejects.
//
//   c++ -std=c++20 -O2 -UNDEBUG -I <7f302d9>/include make_journal_v3.cpp \
//       <7f302d9>/build/libOrderMatcher.a -o make_journal_v3
//   ./make_journal_v3 tests/fixtures/journal_v3.wal

#include "MatchingEngine.h"

#include <cassert>
#include <cstdio>
#include <string>

using namespace OrderMatcher;

int main(int argc, char** argv) {
    assert(argc == 2);
    std::remove(argv[1]);
    MatchingEngine e;
    e.addSymbol(1);
    e.addSymbol(2);
    assert(e.enableJournal(argv[1], Journal::SyncPolicy::Immediate));
    e.start();
    e.submitOrder(1, 1, 101, Side::Buy, 10000, 100, OrderType::Limit);
    e.submitOrder(1, 2, 102, Side::Sell, 10000, 60, OrderType::Limit);   // fills 60 of 1
    e.submitOrder(1, 3, 103, Side::Sell, 10010, 50, OrderType::Limit);
    e.submitOrder(2, 1, 101, Side::Buy, 20000, 10, OrderType::Limit);
    e.checkpoint();
    e.submitOrder(1, 4, 104, Side::Buy, 9990, 30, OrderType::Limit);
    e.submitOrder(2, 5, 105, Side::Sell, 20010, 20, OrderType::Limit);
    e.cancelOrder(1, 3);
    assert(e.cancelReplace(1, 1, 9999, 100));                            // 40 leaves left
    e.stop();
    return 0;
}
