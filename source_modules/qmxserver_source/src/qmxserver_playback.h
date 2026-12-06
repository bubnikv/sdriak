#pragma once

#include "qmxserver_client.h"

namespace qmxserver {
    // Serviced by the source owner. Connects and tears down on the session worker.
    class Playback {
    public:
        using Clock = std::chrono::steady_clock;
        enum class State { Idle, Connecting, WaitingForIq, Streaming, Reconnecting };

        ~Playback();
        void start(std::string host, int port, std::shared_ptr<Client::Stream> output);
        void stop();
        void setFrequency(int64_t frequency);
        void tick(Clock::time_point now);

        State state() const { return m_state; }
        const std::string& error() const { return m_error; }
        std::size_t reconnectAttempt() const { return m_reconnectAttempt; }
        uint64_t droppedIqBlocks() const { return m_client ? m_client->droppedIqBlocks() : 0; }
        bool serverResponding() const { return !m_client || !m_client->tuneOverdue(); }

    private:
        void openConnection();
        void releaseConnection();
        void scheduleReconnect(Clock::time_point now);
        void handleFailure(std::string reason, Clock::time_point now);

        std::string m_host;
        int m_port = 0;
        int64_t m_frequency = 0;
        std::shared_ptr<Client::Stream> m_output;
        std::unique_ptr<Client::Session> m_session;
        Client* m_client = nullptr;
        State m_state = State::Idle;
        std::optional<Clock::time_point> m_firstIqDeadline;
        Clock::time_point m_retryAt{};
        std::size_t m_reconnectAttempt = 0;
        std::string m_error;
    };
}
