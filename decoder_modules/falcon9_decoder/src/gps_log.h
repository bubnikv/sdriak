#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

class FalconGpsLog {
public:
    static constexpr size_t PendingLines = 256;
    static constexpr size_t LinesPerFrame = 16;
    static constexpr size_t DisplayLines = 512;

    struct Batch {
        std::array<std::string, LinesPerFrame> lines;
        size_t count = 0;
        uint64_t dropped = 0;
    };

    void append(std::string_view payload) {
        const auto started = generation.load();
        std::deque<std::string> parsed;
        uint64_t skipped = 0;
        while (!payload.empty()) {
            const auto delimiter = payload.find('\n');
            auto line = payload.substr(0, delimiter);
            if (!line.empty() && line.back() == '\r') { line.remove_suffix(1); }
            parsed.emplace_back(line);
            if (parsed.size() > PendingLines) { parsed.pop_front(); ++skipped; }
            if (delimiter == std::string_view::npos) { break; }
            payload.remove_prefix(delimiter + 1);
        }
        if (parsed.empty()) { return; }

        std::deque<std::string> retired;
        std::lock_guard lock(mutex);
        if (started != generation.load()) { return; }
        if (started != queueGeneration) {
            queueGeneration = started;
            retired.swap(pending);
            dropped = 0;
        }
        for (auto& line : parsed) {
            if (pending.size() == PendingLines) {
                retired.emplace_back(std::move(pending.front()));
                pending.pop_front();
                ++skipped;
            }
            pending.emplace_back(std::move(line));
        }
        dropped += skipped;
    }

    Batch tryTake() {
        Batch batch;
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock || queueGeneration != generation.load()) { return batch; }
        while (!pending.empty() && batch.count < batch.lines.size()) {
            batch.lines[batch.count++] = std::move(pending.front());
            pending.pop_front();
        }
        std::swap(batch.dropped, dropped);
        return batch;
    }

    // The render owner also clears its displayed lines. Any append that was
    // already being prepared belongs to the previous generation.
    void clear() { generation.fetch_add(1); }

private:
    std::atomic<uint64_t> generation{0};
    std::mutex mutex;
    std::deque<std::string> pending;
    uint64_t queueGeneration = 0;
    uint64_t dropped = 0;
};
