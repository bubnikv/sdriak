#pragma once

#include <dsp/types.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

enum Protocol {
    PROTOCOL_TCP_SERVER,
    PROTOCOL_TCP_CLIENT,
    PROTOCOL_UDP
};

enum SampleType {
    SAMPLE_TYPE_INT8,
    SAMPLE_TYPE_INT16,
    SAMPLE_TYPE_INT32,
    SAMPLE_TYPE_FLOAT32
};

namespace iq_exporter {
    // One immutable export request. The network worker owns the listener,
    // peers, and packet writer. DSP produces samples into a peer-specific
    // queue, and the UI observes only the request's status.
    class ExportSession {
    public:
        static constexpr int kMaxPacketSize = 32768;
        enum class Status { Opening, Listening, Connected, Sending, Closed, Failed };

        struct Settings {
            std::string host;
            int port;
            Protocol protocol;
            SampleType sampleType;
            int packetSize;
        };

        explicit ExportSession(Settings settings);
        void run();
        void cancel();
        void consume(const dsp::complex_t* samples, int count);

        Status status() const { return m_status.load(); }
        // Read only after observing Status::Failed.
        const std::string& error() const { return m_error; }
        uint64_t droppedSamples() const { return m_dropped.load(std::memory_order_relaxed); }

    private:
        class InputQueue;

        void serve();
        const Settings m_settings;
        std::atomic<bool> m_cancelled{false};
        std::atomic<Status> m_status{Status::Opening};
        std::string m_error;
        std::atomic<uint64_t> m_dropped{0};
        std::shared_ptr<InputQueue> m_input;
        uint64_t m_inputPosition = 0; // Single DSP producer.
        std::mutex m_waitMutex;
        std::condition_variable m_inputReady;
    };
}
