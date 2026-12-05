#pragma once

#include "sample_reader.h"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct PreparedRecording {
    using SampleConverter = float (*)(const uint8_t*);

    std::unique_ptr<SampleReader> reader;
    SampleConverter convert = nullptr;
    uint32_t sampleRate = 0;
    int channels = 0;
    int blockAlign = 0;
    int bytesPerChannel = 0;
    double centerFrequency = 0;
    std::string description;
};

PreparedRecording prepareRecording(const std::string& path);

// One worker with at most one waiting path. The selected source polls for its
// result once per frame. New requests and cancellation invalidate earlier work.
class RecordingLoader {
public:
    using Request = uint64_t;

    struct Result {
        PreparedRecording recording;
        std::string error;
    };

    explicit RecordingLoader(PreparedRecording (*prepare)(const std::string&) = prepareRecording);
    ~RecordingLoader();

    Request submit(std::string path);
    void cancel();
    std::optional<Result> take(Request request);
    void retire(std::unique_ptr<SampleReader> reader);

private:
    void run();

    struct Job {
        Request id;
        std::string path;
    };

    PreparedRecording (*const m_prepare)(const std::string&);
    std::mutex m_mutex;
    std::condition_variable m_workReady;
    Request m_current = 0;
    std::optional<Job> m_next;
    std::optional<Result> m_result;
    Request m_resultId = 0;
    std::vector<std::unique_ptr<SampleReader>> m_retired;
    bool m_stopping = false;
    std::thread m_worker;
};
