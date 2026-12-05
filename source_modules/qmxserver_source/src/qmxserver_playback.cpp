#include "qmxserver_playback.h"

#include <utils/first_iq_timeout.h>
#include <utils/reconnect_delay.h>
#include <stdexcept>
#include <utility>

namespace qmxserver {
    Playback::~Playback() { stop(); }

    void Playback::start(std::string host, int port, std::shared_ptr<Client::Stream> output) {
        if (m_state != State::Idle) { return; }
        m_host = std::move(host);
        m_port = port;
        m_output = std::move(output);
        m_state = State::Connecting;
        openConnection();
    }

    void Playback::stop() {
        releaseConnection();
        m_state = State::Idle;
        m_reconnectAttempt = 0;
    }

    void Playback::setFrequency(int64_t frequency) {
        m_frequency = frequency;
        if (m_client) { m_client->setFrequency(frequency); }
    }

    void Playback::openConnection() {
        m_error.clear();
        try {
            if (m_port <= 0 || m_port > 65535) { throw std::runtime_error("Port must be between 1 and 65535"); }
            m_session = Client::openSession(m_host, static_cast<uint16_t>(m_port), m_output);
        }
        catch (const std::exception& e) {
            m_error = e.what();
        }
    }

    void Playback::releaseConnection() {
        m_client = nullptr;
        m_firstIqDeadline.reset();
        if (m_session) {
            m_session.reset();
            m_output->stopWriter();
        }
    }

    void Playback::scheduleReconnect(Clock::time_point now) {
        releaseConnection();
        m_error.clear();
        m_state = State::Reconnecting;
        ++m_reconnectAttempt;
        m_retryAt = now + reconnectDelay(m_reconnectAttempt);
    }

    void Playback::handleFailure(std::string reason, Clock::time_point now) {
        if (m_state == State::Reconnecting) {
            scheduleReconnect(now);
            return;
        }
        stop();
        m_error = std::move(reason);
    }

    void Playback::tick(Clock::time_point now) {
        if (m_state == State::Idle) { return; }
        if (m_state == State::Reconnecting && !m_session) {
            if (now < m_retryAt) { return; }
            openConnection();
        }
        if (!m_session) { handleFailure(std::move(m_error), now); return; }
        if (const auto* error = m_session->error()) { handleFailure(*error, now); return; }
        if (!m_client) {
            m_client = m_session->client();
            if (!m_client) { return; }
            m_client->setFrequency(m_frequency);
            if (m_state == State::Connecting) { m_state = State::WaitingForIq; }
        }
        if (const auto* error = m_client->failureReason()) {
            if (m_client->connectionLost() && m_client->receivedIq()) { scheduleReconnect(now); }
            else { handleFailure(error, now); }
            return;
        }
        if (m_state == State::Streaming) { return; }
        if (m_client->receivedIq()) {
            m_state = State::Streaming;
            m_reconnectAttempt = 0;
        }
        else if (m_client->initialTuneDelivered()) {
            if (!m_firstIqDeadline) { m_firstIqDeadline = now + sources::kFirstIqTimeout; }
            else if (now >= *m_firstIqDeadline) { handleFailure("QMX Server did not send IQ samples", now); }
        }
    }
}
