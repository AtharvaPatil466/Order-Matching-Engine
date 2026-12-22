#pragma once
// Rewrites a journal this build wrote into the layout older builds used, for
// tests about what older files MEAN (a v2 replace record, a missing header).
// The bytes are spelled out here rather than taken from Journal.h, so a change
// to its v3 path cannot move both sides at once. Compatibility with the real
// v3 code is JournalFormatV4Test's, over a file that code wrote.

#include "Journal.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

inline constexpr size_t kV3Header = 24;   // magic 8, version 4, record size 4, epoch 8
inline constexpr size_t kV3Record = 134;  // 130 bytes of fields, CRC32-C of them

// `version` 1-3, or 0 for a file from before the header existed. `edit` may
// change each record first.
inline void rewriteAsOldJournal(const std::string& path, uint32_t version,
                                const std::function<void(OrderMatcher::JournalEntry&)>& edit = {}) {
    std::vector<OrderMatcher::JournalEntry> entries;
    {
        OrderMatcher::Journal j(path);
        entries = j.readAll(true, true);
    }
    FILE* f = std::fopen(path.c_str(), "wb");
    assert(f);
    if (version != 0) {
        char header[kV3Header] = {'O', 'B', 'J', 'R', 'N', 'L', 0, 0};
        const uint32_t recordSize = kV3Record;
        const uint64_t epoch = 1;
        std::memcpy(header + 8, &version, 4);
        std::memcpy(header + 12, &recordSize, 4);
        std::memcpy(header + 16, &epoch, 8);
        const size_t n = std::fwrite(header, 1, sizeof header, f);
        assert(n == sizeof header);
        (void)n;
    }
    for (auto& e : entries) {
        if (edit) edit(e);
        char rec[kV3Record];
        std::memcpy(rec, &e, kV3Record - 4);
        const uint32_t crc = OrderMatcher::computeCRC32(rec, kV3Record - 4);
        std::memcpy(rec + kV3Record - 4, &crc, 4);
        const size_t n = std::fwrite(rec, 1, sizeof rec, f);
        assert(n == sizeof rec);
        (void)n;
    }
    std::fclose(f);
}
