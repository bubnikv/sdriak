#pragma once

#include "qmxserver_protocol.h"

#include <dsp/stream.h>
#include <dsp/types.h>
#include <utils/source_session.h>

#include <chrono>
#include <optional>

namespace qmxserver {
    class Client {
    public:
        using Stream = dsp::stream<dsp::complex_t>;
        using Session = SourceSession<Client>;

        static std::unique_ptr<Session> openSession(std::string host, uint16_t port, std::shared_ptr<Stream> output);
        ~Client();

        void setFrequency(int64_t frequency);
        bool initialTuneDelivered() const { return m_initialTuneDelivered.load(); }
        bool receivedIq() const { return m_receivedIq.load(); }
        const char* failureReason() const { return m_failure.load(); }
        bool connectionLost() const { return m_connectionLost.load(); }
        // A tune has gone unacknowledged for several seconds on a live link.
        bool tuneOverdue() const { return m_tuneOverdue.load(); }
        uint64_t droppedIqBlocks() const { return m_droppedIq.load(std::memory_order_relaxed); }

    private:
        class Connection;
        using Clock = std::chrono::steady_clock;

        Client(std::unique_ptr<Connection> connection, Stream& output, const std::atomic<bool>& cancelled);
        bool stopping() const;
        void fail(const char* reason);
        void runTransport();
        bool sendPendingFrequency();
        void enqueueIq(const uint8_t* data);
        void runIq();

        Stream& m_output;
        const std::atomic<bool>& m_cancelled;
        std::atomic<bool> m_closing{false};
        std::atomic<bool> m_receivedIq{false};
        std::atomic<bool> m_initialTuneDelivered{false};
        std::atomic<const char*> m_failure{nullptr};
        std::atomic<bool> m_connectionLost{false};
        std::atomic<bool> m_tuneOverdue{false};
        std::atomic<uint64_t> m_droppedIq{0};

        std::mutex m_tuneMutex;
        std::optional<int64_t> m_pendingFrequency;

        // ENet worker only, including the packet release callback.
        bool m_frequencyInFlight = false;
        Clock::time_point m_tuneDeadline{};

        // Keep at most eight waiting packets when downstream is slow. The
        // ENet worker never waits for the DSP consumer to accept samples.
        std::mutex m_iqMutex;
        std::condition_variable m_iqReady;
        std::array<IqBlock, 8> m_iqQueue;
        size_t m_iqHead = 0;
        size_t m_iqCount = 0;

        std::thread m_transportWorker;
        std::thread m_iqWorker;
        // Destroy before the state referenced by any queued ENet callback.
        std::unique_ptr<Connection> m_connection;
    };
}
