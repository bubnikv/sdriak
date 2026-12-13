#pragma once

#include <utils/session_worker.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace rigctl_client {
    // The worker owns the connection. Tuning producers only publish the
    // latest requested frequency, even when a command is awaiting its reply.
    class Session {
    public:
        enum class Status { Connecting, Connected, Failed };

        Session(std::string host, int port);
        void run();
        void cancel();
        void tune(double frequency);

        Status status() const { return m_status.load(); }
        // Read only after observing Status::Failed.
        const std::string& error() const { return m_error; }
        // Published with Status::Connected and immutable after that.
        std::optional<double> initialFrequency() const { return m_initialFrequency; }
        int frequencyReadStatus() const { return m_frequencyReadStatus; }
        int tuneStatus() const { return m_tuneStatus.load(); }

    private:
        const std::string m_host;
        const int m_port;
        std::atomic<bool> m_cancelled{false};
        std::atomic<Status> m_status{Status::Connecting};
        std::atomic<int> m_tuneStatus{0};
        std::optional<double> m_initialFrequency;
        int m_frequencyReadStatus = 0;
        std::string m_error;
        std::mutex m_mutex;
        std::condition_variable m_ready;
        std::optional<double> m_frequency;
    };

    // The UI owner polls the current request and schedules retries. Only the
    // new session's tune callback is installed when a connection is admitted.
    class Connection {
    public:
        using Clock = std::chrono::steady_clock;
        enum class State { Idle, Connecting, Connected, Reconnecting };
        enum class Update { None, Connected, Disconnected };

        ~Connection();
        void start(std::string host, int port);
        void stop();
        Update tick(Clock::time_point now);

        State state() const { return m_state; }
        const std::string& error() const { return m_error; }
        std::optional<double> initialFrequency() const { return m_state == State::Connected ? m_session->initialFrequency() : std::nullopt; }
        int frequencyReadStatus() const { return m_state == State::Connected ? m_session->frequencyReadStatus() : 0; }
        int tuneStatus() const { return m_session ? m_session->tuneStatus() : 0; }
        std::function<void(double)> tuneHandler() const;

    private:
        void openSession();
        void cancelSession();
        Update retry(std::string reason, Clock::time_point now);

        std::string m_host;
        int m_port = 0;
        std::unique_ptr<SessionWorker> m_worker;
        std::shared_ptr<Session> m_session;
        State m_state = State::Idle;
        std::string m_error;
        Clock::time_point m_retryAt{};
        std::size_t m_attempt = 0;
    };
}
