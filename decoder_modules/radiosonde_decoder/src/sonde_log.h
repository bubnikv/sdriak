#pragma once

#include "decode/common.hpp"
#include "gpx.hpp"
#include "ptu.hpp"
#include <utils/latest_value.h>
#include <utils/session_worker.h>

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <variant>

// File changes and accepted points share one ordered queue. The DSP callback
// can drop a log point under backpressure while its display snapshot proceeds.
class SondeLog : public std::enable_shared_from_this<SondeLog> {
public:
    enum File { GPX, PTU };

    struct FileResult {
        uint64_t request = 0;
        bool open = false;
        std::string path;
    };

    uint64_t setFile(File file, std::optional<std::string> path);
    void append(std::shared_ptr<const SondeFullData> point, uint64_t track);
    bool tryTakeResult(File file, FileResult& result);
    void retire();
    // The app loop has ended, or a test needs to verify the closed output.
    void waitRetired();

private:
    struct FileChange {
        File file;
        uint64_t request;
        std::optional<std::string> path;
    };
    struct Point {
        std::shared_ptr<const SondeFullData> data;
        uint64_t track;
    };

    void schedule();
    void drain();
    void apply(FileChange change);
    void write(const Point& point);

    std::mutex mutex;
    std::condition_variable finished;
    std::deque<std::variant<FileChange, Point>> pending;
    std::array<uint64_t, 2> requested{};
    uint64_t nextRequest = 0;
    unsigned pendingPoints = 0;
    unsigned pendingChanges = 0;
    unsigned dropped = 0;
    bool retiring = false;
    bool retired = false;

    // Owned exclusively by the worker.
    GPXWriter gpx;
    PTUWriter ptu;
    uint64_t currentTrack = 0;
    std::array<LatestValue<FileResult>, 2> results;
    SessionWorker worker;
};
