#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

// A serial worker with one waiting job. Replacing the waiting job or retiring
// the owner does not wait for the active job. Active jobs own their captures
// and observe their own cancellation.
class SessionWorker {
public:
    SessionWorker() {
        std::thread([state = m_state] { state->run(); }).detach();
    }

    ~SessionWorker() {
        std::function<void()> abandoned;
        {
            std::lock_guard lock(m_state->mutex);
            m_state->stopping = true;
            abandoned.swap(m_state->next);
        }
        m_state->ready.notify_one();
    }

    SessionWorker(const SessionWorker&) = delete;
    SessionWorker& operator=(const SessionWorker&) = delete;

    void submit(std::function<void()> job) {
        {
            std::lock_guard lock(m_state->mutex);
            m_state->next.swap(job);
        }
        m_state->ready.notify_one();
    }

    // Shutdown only, after the owner has cancelled its outstanding requests.
    void waitIdle() {
        std::unique_lock lock(m_state->mutex);
        m_state->idle.wait(lock, [this] { return !m_state->active && !m_state->next; });
    }

private:
    struct State {
        void run() {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock lock(mutex);
                    ready.wait(lock, [this] { return stopping || bool(next); });
                    if (stopping) { return; }
                    job.swap(next);
                    active = true;
                }
                job();
                job = nullptr;
                {
                    std::lock_guard lock(mutex);
                    active = false;
                }
                idle.notify_all();
            }
        }

        std::mutex mutex;
        std::condition_variable ready;
        std::condition_variable idle;
        std::function<void()> next;
        bool active = false;
        bool stopping = false;
    };

    const std::shared_ptr<State> m_state = std::make_shared<State>();
};
