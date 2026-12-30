#pragma once
// JsonStderrSink's lines, written by a thread of their own. The workers and the
// order port log each order and fill, so a write there made trading wait for
// whoever reads the log, and stop when nobody did (a full pipe). Now a line is
// queued in memory. Past kMaxQueued it is dropped, and the log says how many were.
//
// The order of lines is the order they were logged in. A line is on its way out as
// soon as the writer has it, so only a kill -9 or a crash loses the last few: every
// orderly end calls flush() first (OrderEngine: atexit, and before each _Exit).

#include "StructuredLog.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <poll.h>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>

namespace OrderMatcher {

class QueuedLogSink : public StructuredSink {
public:
    static constexpr size_t kMaxQueued = 4u << 20;   // bytes
    // A pipe takes this much in one piece, so no other writer's text lands in a line
    // (POSIX: at least 512, 4096 on Linux; a longer line goes out alone).
    static constexpr size_t kChunk = 512;

    // Never destroyed: its writer can be inside a write that does not return, and
    // threads may log until the process ends.
    static QueuedLogSink& create(int fd = STDERR_FILENO) { return *new QueuedLogSink(fd); }

    void log(const LogEvent& e) override {
        const std::string line = jsonLogLine(e);
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (queued_.size() + line.size() > kMaxQueued) {
                ++droppedSinceSaid_;
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            queued_ += line;
        }
        work_.notify_one();
    }

    // Until everything logged is written, or `limit`: a stuck log must not hold an exit.
    void flush(std::chrono::milliseconds limit) override {
        std::unique_lock<std::mutex> lock(mu_);
        idle_.wait_for(lock, limit, [this] { return queued_.empty() && !writing_; });
    }

    uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }

private:
    explicit QueuedLogSink(int fd) : fd_(fd) {
        std::thread([this] { run(); }).detach();
    }

    void run() {
        std::unique_lock<std::mutex> lock(mu_);
        for (;;) {
            work_.wait(lock, [this] { return !queued_.empty(); });
            std::string batch;
            batch.swap(queued_);
            const uint64_t lost = std::exchange(droppedSinceSaid_, 0);
            writing_ = true;
            lock.unlock();
            // The lost ones came after everything in this batch.
            if (lost > 0)
                batch += jsonLogLine(obEvent("log_lines_dropped", LogSeverity::Warn)
                                         .kv("lines", static_cast<unsigned long long>(lost)));
            write(batch);
            lock.lock();
            writing_ = false;
            if (queued_.empty()) idle_.notify_all();
        }
    }

    void write(std::string_view text) {
        while (!text.empty()) {
            size_t n = text.size();
            if (n > kChunk) {
                n = text.rfind('\n', kChunk - 1);
                if (n == std::string_view::npos) n = text.find('\n');
                ++n;
            }
            std::string_view piece = text.substr(0, n);
            text.remove_prefix(n);
            while (!piece.empty()) {
                const ssize_t w = ::write(fd_, piece.data(), piece.size());
                if (w >= 0) {
                    piece.remove_prefix(static_cast<size_t>(w));
                } else if (errno == EAGAIN) {
                    pollfd ready{fd_, POLLOUT, 0};
                    ::poll(&ready, 1, 1000);
                } else if (errno != EINTR) {
                    break;   // nobody has the other end, or the disk is full
                }
            }
        }
    }

    const int fd_;
    std::mutex mu_;
    std::condition_variable work_, idle_;
    std::string queued_;
    uint64_t droppedSinceSaid_{0};
    bool writing_{false};
    std::atomic<uint64_t> dropped_{0};
};

}  // namespace OrderMatcher
