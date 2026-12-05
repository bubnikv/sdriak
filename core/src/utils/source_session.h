#pragma once

#include "session_worker.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

// For a source with one live receiver. The control owner borrows the client
// until cancellation. The worker owns construction and destruction, including
// any socket waits and joins. Only the latest waiting attempt is retained.
// The factory can observe cancellation during its handshake. Its captures
// stay alive until after the client has been destroyed.
template<class Client>
class SourceSession {
public:
    using Factory = std::function<std::unique_ptr<Client>(const std::atomic<bool>& cancelled)>;

    static std::unique_ptr<SourceSession> open(Factory factory) {
        // There is one worker per client type. It can finish a cancelled
        // attempt after its module instance has been removed.
        static auto* const worker = new SessionWorker;
        auto session = std::unique_ptr<SourceSession>(new SourceSession);
        worker->submit([state = session->m_state, factory = std::move(factory)] {
            state->run(factory);
        });
        return session;
    }

    ~SourceSession() { cancel(); }
    SourceSession(const SourceSession&) = delete;
    SourceSession& operator=(const SourceSession&) = delete;

    // The owner must release all borrowed pointers before calling cancel().
    void cancel() {
        {
            std::lock_guard lock(m_state->mutex);
            m_state->cancelled = true;
            m_state->client = nullptr;
        }
        m_state->changed.notify_one();
    }

    Client* client() const { return m_state->client.load(); }
    const std::string* error() const { return m_state->failed ? &m_state->error : nullptr; }

private:
    SourceSession() = default;

    struct State {
        void run(const Factory& factory) {
            if (cancelled) { return; }
            try {
                auto peer = factory(cancelled);
                std::unique_lock lock(mutex);
                if (cancelled) { return; }
                if (!peer) { throw std::runtime_error("Receiver connection did not return a client"); }
                client = peer.get();
                changed.wait(lock, [this] { return cancelled.load(); });
                client = nullptr;
            }
            catch (const std::exception& ex) {
                error = ex.what();
                failed = true;
            }
        }

        std::mutex mutex;
        std::condition_variable changed;
        std::atomic<bool> cancelled{false};
        std::atomic<Client*> client{nullptr};
        std::atomic<bool> failed{false};
        std::string error;
    };

    const std::shared_ptr<State> m_state = std::make_shared<State>();
};
