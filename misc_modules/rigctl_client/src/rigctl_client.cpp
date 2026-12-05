#include "rigctl_client.h"

#include <utils/proto/rigctl.h>
#include <utils/reconnect_delay.h>

#include <chrono>
#include <cmath>
#include <utility>

namespace rigctl_client {
    using namespace std::chrono_literals;

    Session::Session(std::string host, int port) : m_host(std::move(host)), m_port(port) {}

    void Session::cancel() {
        {
            std::lock_guard lock(m_mutex);
            m_cancelled = true;
            m_frequency.reset();
        }
        m_ready.notify_one();
    }

    void Session::tune(double frequency) {
        if (!std::isfinite(frequency)) { return; }
        {
            std::lock_guard lock(m_mutex);
            if (m_cancelled) { return; }
            m_frequency = frequency;
            m_tuneStatus = 0;
        }
        m_ready.notify_one();
    }

    void Session::run() {
        if (m_cancelled) { return; }
        try {
            auto peer = net::rigctl::connect(m_host, m_port, 5000);
            if (m_cancelled) { return; }
            m_status = Status::Connected;

            for (;;) {
                std::optional<double> frequency;
                {
                    std::unique_lock lock(m_mutex);
                    m_ready.wait_for(lock, 100ms, [this] { return m_cancelled || m_frequency.has_value(); });
                    if (m_cancelled) { return; }
                    frequency = std::exchange(m_frequency, std::nullopt);
                }
                if (!frequency) {
                    peer->checkIdle();
                    continue;
                }
                const int result = peer->setFreq(*frequency, m_cancelled);
                {
                    std::lock_guard lock(m_mutex);
                    // A rejection for a target already replaced by the
                    // user cannot describe the current tune request.
                    if (!m_cancelled && !m_frequency) { m_tuneStatus = result; }
                    m_receivedTuneReply = true;
                }
            }
        }
        catch (const std::exception& e) {
            if (!m_cancelled) {
                m_error = e.what();
                m_status = Status::Failed;
            }
        }
    }

    Connection::~Connection() { stop(); }

    void Connection::start(std::string host, int port) {
        if (m_state != State::Idle) { return; }
        m_host = std::move(host);
        m_port = port;
        m_state = State::Connecting;
        openSession();
    }

    void Connection::stop() {
        cancelSession();
        m_state = State::Idle;
        m_wasConnected = false;
        m_attempt = 0;
        m_error.clear();
    }

    void Connection::openSession() {
        try {
            auto request = std::make_shared<Session>(m_host, m_port);
            if (!m_worker) { m_worker = std::make_unique<SessionWorker>(); }
            m_worker->submit([request] { request->run(); });
            m_session = std::move(request);
        }
        catch (const std::exception& e) { m_error = e.what(); }
    }

    void Connection::cancelSession() {
        if (m_session) { m_session->cancel(); }
        m_session.reset();
    }

    Connection::Update Connection::retry(std::string reason, Clock::time_point now) {
        cancelSession();
        m_error = std::move(reason);
        m_state = State::Reconnecting;
        m_retryAt = now + reconnectDelay(++m_attempt);
        return Update::Disconnected;
    }

    Connection::Update Connection::tick(Clock::time_point now) {
        if (m_state == State::Idle) { return Update::None; }
        if (m_state == State::Reconnecting && !m_session) {
            if (now < m_retryAt) { return Update::None; }
            openSession();
        }
        if (!m_session) { return retry(std::move(m_error), now); }
        const auto status = m_session->status();
        if (status == Session::Status::Failed) { return retry(m_session->error(), now); }
        if (status != Session::Status::Connected) { return Update::None; }

        if (m_state == State::Connecting || m_state == State::Reconnecting) {
            m_error.clear();
            if (m_wasConnected) {
                m_state = State::Synchronizing;
                return Update::Reconnected;
            }
            m_wasConnected = true;
            m_state = State::Connected;
            m_attempt = 0;
            return Update::Connected;
        }
        // A rig that accepts TCP but fails the resync is still in the same outage.
        if (m_state == State::Synchronizing && m_session->receivedTuneReply()) {
            m_state = State::Connected;
            m_attempt = 0;
        }
        return Update::None;
    }

    std::function<void(double)> Connection::tuneHandler() const {
        std::weak_ptr<Session> current = m_session;
        return [current](double frequency) {
            if (auto request = current.lock()) { request->tune(frequency); }
        };
    }
}
