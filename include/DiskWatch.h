#pragma once
// Says once when a disk the engine writes to is nearly full. A full one halts
// the journal, and with it all trading, until a restart (docs/Runbook.md §7).

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// What is left for this process on the disk of `file`, which need not exist
// yet. Nothing, when the disk cannot be asked: that is worth an alert too.
inline std::filesystem::space_info diskSpaceOf(const std::string& file) {
    const auto dir = std::filesystem::path(file).parent_path();
    std::error_code ec;
    const auto space = std::filesystem::space(dir.empty() ? "." : dir, ec);
    return ec ? std::filesystem::space_info{} : space;
}

class DiskWatch {
public:
    using Space = std::function<std::filesystem::space_info(const std::string&)>;
    using Warn  = std::function<void(const std::string& file, uint64_t freeBytes, uint64_t capacity)>;

    static constexpr unsigned kWarnPercent  = 10;   // free, below which it warns
    static constexpr unsigned kRearmPercent = 15;   // free, from which it may warn again

    // `files` may hold empty names: features that are off.
    explicit DiskWatch(const std::vector<std::string>& files, Space space = diskSpaceOf)
        : space_(std::move(space)) {
        for (const auto& f : files) {
            const auto dir = std::filesystem::path(f).parent_path();
            const bool known = std::any_of(disks_.begin(), disks_.end(), [&](const Disk& d) {
                return std::filesystem::path(d.file).parent_path() == dir;
            });
            if (!f.empty() && !known) disks_.push_back({f});
        }
    }

    void check(const Warn& warn) {
        for (auto& d : disks_) {
            const auto s = space_(d.file);
            const uint64_t percent = s.capacity ? s.available / std::max<uint64_t>(1, s.capacity / 100) : 0;
            if (percent >= kRearmPercent) d.warned = false;
            if (percent >= kWarnPercent || d.warned) continue;
            d.warned = true;
            warn(d.file, s.available, s.capacity);
        }
    }

private:
    struct Disk {
        std::string file;
        bool        warned{false};
    };
    Space             space_;
    std::vector<Disk> disks_;
};
