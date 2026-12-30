#include <gui/ui_dispatcher.h>
#include <utils/flog.h>

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <utility>

namespace gui {
    void UiDispatcher::open() {
        std::lock_guard lock(m_mutex);
        if (m_uiThread != std::thread::id{}) {
            throw std::logic_error("UI dispatcher is already open");
        }
        m_uiThread = std::this_thread::get_id();
        m_postingEnabled = true;
        ++m_generation;
    }

    bool UiDispatcher::isUiThread() const {
        std::lock_guard lock(m_mutex);
        return m_uiThread == std::this_thread::get_id();
    }

    void UiDispatcher::setPostingEnabled(bool enabled) {
        std::lock_guard lock(m_mutex);
        if (m_uiThread == std::this_thread::get_id()) { m_postingEnabled = enabled; }
    }

    void UiDispatcher::setWakeHandler(Task wake) {
        std::lock_guard lock(m_mutex);
        if (m_uiThread == std::this_thread::get_id()) { m_wake = std::move(wake); }
    }

    bool UiDispatcher::admit(std::unique_lock<std::mutex>& lock, const Task& task, std::size_t queued,
                             std::optional<uint64_t> expectedGeneration) {
        auto rejection = Rejection::None;
        if (!task) { rejection = Rejection::EmptyTask; }
        else if (!m_postingEnabled) { rejection = Rejection::PostingDisabled; }
        else if (queued >= kMaxPendingTasks) { rejection = Rejection::QueueFull; }
        else if (expectedGeneration && *expectedGeneration != generation()) { rejection = Rejection::StaleGeneration; }

        if (rejection == Rejection::None) { return true; }

        const auto rejected = ++m_diagnostics.rejected;
        const auto now = m_now();
        const auto index = static_cast<std::size_t>(rejection);
        auto& nextLog = m_nextRejectionLog[index];
        const bool log = !nextLog || now >= *nextLog;
        if (log) { nextLog = now + kLogInterval; }
        lock.unlock();
        if (log) {
            static constexpr std::array reasons = {
                "task is empty", "dispatcher is closed or paused", "queue is full", "UI generation has ended"
            };
            static_assert(reasons.size() == static_cast<std::size_t>(Rejection::Count));
            flog::warn("UI dispatcher rejected a task ({} total): {}", rejected, reasons[index]);
        }
        return false;
    }

    bool UiDispatcher::post(Task task, std::optional<uint64_t> expectedGeneration) {
        std::unique_lock lock(m_mutex);
        if (!admit(lock, task, m_tasks.size(), expectedGeneration)) { return false; }
        m_tasks.push_back({std::move(task), m_now(), std::nullopt, 0});
        m_diagnostics.highWaterMark = (std::max)(m_diagnostics.highWaterMark, m_tasks.size());
        if (m_tasks.size() == 1 && m_wake) {
            auto wake = m_wake;
            lock.unlock();
            wake();
        }
        return true;
    }

    uint64_t UiDispatcher::postAt(Clock::time_point when, Task task) {
        std::unique_lock lock(m_mutex);
        if (!admit(lock, task, m_delayed.size(), std::nullopt)) { return 0; }
        const bool earliest = m_delayed.empty() || when < m_delayed.begin()->first;
        const auto id = ++m_lastDelayedId;
        m_delayed.emplace(when, Delayed{id, std::move(task)});
        // The app thread asks for the next due time before it blocks.
        if (earliest && m_wake && m_uiThread != std::this_thread::get_id()) {
            auto wake = m_wake;
            lock.unlock();
            wake();
        }
        return id;
    }

    void UiDispatcher::withdraw(uint64_t id) {
        Task withdrawn; // destroyed outside the lock
        std::lock_guard lock(m_mutex);
        const auto it = std::find_if(m_delayed.begin(), m_delayed.end(), [id](const auto& entry) { return entry.second.id == id; });
        if (it == m_delayed.end()) { return; }
        withdrawn = std::move(it->second.task);
        m_delayed.erase(it);
    }

    UiDispatcher::Clock::duration UiDispatcher::untilNextDue(Clock::duration limit) const {
        std::unique_lock lock(m_mutex, std::try_to_lock);
        if (!lock) { return Clock::duration::zero(); }
        if (m_delayed.empty()) { return limit; }
        return std::clamp(m_delayed.begin()->first - m_now(), Clock::duration::zero(), limit);
    }

    bool UiDispatcher::drain(std::size_t maxTasks, Clock::duration budget) {
        const auto started = m_now();
        std::size_t count;
        uint64_t generation;
        {
            std::unique_lock lock(m_mutex, std::try_to_lock);
            if (!lock) { return true; }
            if (m_uiThread != std::this_thread::get_id()) { return false; }
            while (!m_delayed.empty() && m_delayed.begin()->first <= started && m_tasks.size() < kMaxPendingTasks) {
                auto& [due, delayed] = *m_delayed.begin();
                m_tasks.push_back({std::move(delayed.task), started, due, delayed.id});
                m_delayed.erase(m_delayed.begin());
            }
            m_diagnostics.highWaterMark = (std::max)(m_diagnostics.highWaterMark, m_tasks.size());
            count = (std::min)(maxTasks, m_tasks.size());
            generation = this->generation();
        }

        for (std::size_t i = 0; i < count; ++i) {
            Task task;
            Clock::time_point taskStart;
            {
                std::unique_lock lock(m_mutex, std::try_to_lock);
                if (!lock || m_tasks.empty() || generation != this->generation()) { break; }
                taskStart = m_now();
                if (taskStart - started >= budget) {
                    ++m_diagnostics.budgetYields;
                    break;
                }
                auto& entry = m_tasks.front();
                m_diagnostics.maxQueueDelay = (std::max)(m_diagnostics.maxQueueDelay, taskStart - entry.queuedAt);
                task.swap(entry.task);
                m_tasks.pop_front();
            }
            try {
                task();
                ++m_diagnostics.completed;
            }
            catch (const std::exception& e) {
                reportFailure(e.what());
            }
            catch (...) {
                reportFailure("unknown exception");
            }
            task = nullptr;
            m_diagnostics.lastTask = m_now() - taskStart;
            m_diagnostics.maxTask = (std::max)(m_diagnostics.maxTask, m_diagnostics.lastTask);
        }
        m_diagnostics.lastDrain = m_now() - started;
        m_diagnostics.maxDrain = (std::max)(m_diagnostics.maxDrain, m_diagnostics.lastDrain);
        std::unique_lock lock(m_mutex, std::try_to_lock);
        return !lock || !m_tasks.empty();
    }

    void UiDispatcher::reportFailure(const char* reason) {
        const auto failed = ++m_diagnostics.failed;
        const auto now = m_now();
        if (m_nextFailureLog && now < *m_nextFailureLog) {
            ++m_unloggedFailures;
            return;
        }
        m_nextFailureLog = now + kLogInterval;
        ++m_diagnostics.loggedFailures;
        const auto unlogged = std::exchange(m_unloggedFailures, 0);
        if (unlogged == 0) { flog::error("UI dispatcher task failed ({} total): {}", failed, reason); }
        else { flog::error("UI dispatcher task failed ({} total, {} not logged): {}", failed, unlogged, reason); }
    }

    std::optional<UiDispatcher::Diagnostics> UiDispatcher::diagnostics() const {
        std::unique_lock lock(m_mutex, std::try_to_lock);
        if (!lock || m_uiThread != std::this_thread::get_id()) { return std::nullopt; }
        Diagnostics sample = m_diagnostics;
        sample.pending = m_tasks.size();
        if (!m_tasks.empty()) { sample.oldestQueuedAge = m_now() - m_tasks.front().queuedAt; }
        return sample;
    }

    void UiDispatcher::close() {
        std::deque<Entry> discarded;
        Task wake;
        {
            std::lock_guard lock(m_mutex);
            m_uiThread = {};
            wake.swap(m_wake);
            m_postingEnabled = false;
            ++m_generation;
            discarded.swap(m_tasks);
            for (auto& entry : discarded) {
                if (entry.due) { m_delayed.emplace(*entry.due, Delayed{entry.id, std::move(entry.task)}); }
                else { ++m_diagnostics.discarded; }
            }
        }
    }

    UiDispatcher& uiDispatcher() {
        // Workers can still submit during desktop shutdown. Keep the closed
        // dispatcher valid until process exit.
        static auto* const dispatcher = new UiDispatcher;
        return *dispatcher;
    }
}
