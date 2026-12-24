// The warning before a disk fills: once per disk, again only after it recovered.
#include "DiskWatch.h"

#include <cassert>
#include <cstdio>
#include <map>

int main() {
    std::map<std::string, uint64_t> freeOf{{"/a/journal.wal", 500}, {"/b/itch.store", 500}};
    std::vector<std::string> warned;
    // The report store shares the journal's directory; the second name is a feature that is off.
    DiskWatch watch({"/a/journal.wal", "", "/a/journal.wal.reports", "/b/itch.store"},
                    [&](const std::string& f) {
                        return std::filesystem::space_info{1000, freeOf.at(f), freeOf.at(f)};
                    });
    const auto check = [&] {
        warned.clear();
        watch.check([&](const std::string& f, uint64_t left, uint64_t capacity) {
            assert(left == freeOf.at(f) && capacity == 1000);
            warned.push_back(f);
        });
        return warned;
    };
    using Files = std::vector<std::string>;
    assert(check().empty());
    freeOf["/a/journal.wal"] = 100;   // exactly 10%
    assert(check().empty());
    freeOf["/a/journal.wal"] = 99;
    assert(check() == Files{"/a/journal.wal"});
    freeOf["/a/journal.wal"] = 0;
    assert(check().empty() && "said again");
    freeOf["/b/itch.store"] = 1;
    assert(check() == Files{"/b/itch.store"} && "one disk's warning hid the other's");
    freeOf["/a/journal.wal"] = 149;   // not enough to warn again: a checkpoint moves it back and forth
    assert(check().empty());
    freeOf["/a/journal.wal"] = 50;
    assert(check().empty());
    freeOf["/a/journal.wal"] = 150;
    assert(check().empty());
    freeOf["/a/journal.wal"] = 50;
    assert(check() == Files{"/a/journal.wal"});

    // The real call: this directory, a file that is not there yet, and a disk
    // that cannot be asked, which counts as full.
    assert(diskSpaceOf("not-there.wal").available > 0);
    assert(diskSpaceOf("/no/such/directory/journal.wal").capacity == 0);
    int unknown = 0;
    DiskWatch({"/no/such/directory/journal.wal"}).check([&](auto&&...) { ++unknown; });
    assert(unknown == 1);
    std::puts("DiskWatchTest passed");
}
