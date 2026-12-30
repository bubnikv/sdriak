#pragma once

#include <gui/ui_dispatcher.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace gui {
    // Runs a callback once on the app thread when a time has come, also while
    // the window draws no frame. For work that repeats, the callback starts
    // the timer again. It runs as a UiDispatcher task, before the frame, with
    // the accuracy of about a frame: it must return promptly and must not call
    // ImGui or GL. A worker that has a result posts it instead.
    //
    // App thread only. The callback may start, stop or destroy its own timer.
    // A wait outlives close() and ends after the next open(), when Android
    // restarts the UI around the living modules.
    class UiTimer {
    public:
        using Clock = UiDispatcher::Clock;

        explicit UiTimer(std::function<void()> callback, UiDispatcher& dispatcher = uiDispatcher())
            : m_dispatcher(dispatcher), m_callback(std::make_shared<const std::function<void()>>(std::move(callback))) {}
        UiTimer(const UiTimer&) = delete;
        UiTimer& operator=(const UiTimer&) = delete;
        ~UiTimer() { stop(); }

        // Replaces the time of a waiting timer. False if the dispatcher
        // rejects it, as in the headless server; the timer is stopped then.
        bool start(Clock::time_point when) {
            stop();
            auto wait = std::make_shared<UiTimer*>(this);
            m_task = m_dispatcher.postAt(when, [wait = std::weak_ptr<UiTimer*>(wait)] { fire(wait); });
            if (!m_task) { return false; }
            m_wait = std::move(wait);
            return true;
        }

        void stop() {
            if (!m_wait) { return; }
            m_wait.reset(); // for a task that is in the queue already
            m_dispatcher.withdraw(m_task);
        }

    private:
        static void fire(const std::weak_ptr<UiTimer*>& wait) {
            // Expired: the timer was stopped, started again or destroyed.
            const auto current = wait.lock();
            if (!current) { return; }
            UiTimer& timer = **current;
            const auto callback = timer.m_callback; // outlives a timer destroyed by it
            timer.m_wait.reset();
            (*callback)();
        }

        UiDispatcher& m_dispatcher;
        const std::shared_ptr<const std::function<void()>> m_callback;
        std::shared_ptr<UiTimer*> m_wait; // held while the timer waits
        uint64_t m_task = 0;              // of the dispatcher, while m_wait is held
    };
}
