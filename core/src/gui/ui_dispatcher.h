#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

namespace gui {
    // Hands short UI state changes from workers to the app thread. Tasks run
    // between frames and may rely on UI thread affinity. They may also run
    // while the app has no window (Android in the background), so they must
    // not call ImGui or GL. Widget drawing needs its own frame callback.
    // Capture values or check the lifetime of owners that may be destroyed
    // before a queued task runs.
    class UiDispatcher {
    public:
        using Clock = std::chrono::steady_clock;
        using Task = std::function<void()>;
        using Now = Clock::time_point (*)();
        static constexpr std::size_t kMaxPendingTasks = 1024;
        static constexpr auto kDefaultBudget = std::chrono::milliseconds(1);
        // Rejections and task failures each log at most once per interval.
        static constexpr auto kLogInterval = std::chrono::seconds(1);

        struct Diagnostics {
            std::size_t pending = 0;
            std::size_t highWaterMark = 0;
            uint64_t rejected = 0;
            uint64_t discarded = 0;
            uint64_t completed = 0;
            uint64_t failed = 0;
            // Failures written to the log. The rest are summarized in the next line.
            uint64_t loggedFailures = 0;
            uint64_t budgetYields = 0;
            Clock::duration oldestQueuedAge{};
            Clock::duration maxQueueDelay{};
            Clock::duration lastDrain{};
            Clock::duration maxDrain{};
            Clock::duration lastTask{};
            Clock::duration maxTask{};
        };

        UiDispatcher() = default;
        explicit UiDispatcher(Now now) : m_now(now) {}

        // Called by the app thread at the start of its UI lifetime.
        void open();
        bool isUiThread() const;
        // The UI owner can reject new posts temporarily. Already queued
        // tasks keep their FIFO order.
        void setPostingEnabled(bool enabled);
        // App thread. Called by the post that makes an empty queue non-empty,
        // on the posting thread and outside the lock, so an app loop that
        // blocks between frames can wake up and drain. Cleared by close().
        void setWakeHandler(Task wake);
        // Changes when the app opens or closes the dispatcher.
        uint64_t generation() const { return m_generation.load(std::memory_order_relaxed); }

        // Any thread. Always queues in FIFO order. False means the task was
        // rejected because the dispatcher is closed, full, the task is empty,
        // or its expected UI generation has ended.
        [[nodiscard]] bool post(Task task, std::optional<uint64_t> expectedGeneration = std::nullopt);

        // Any thread. Like post(), but the task joins the queue in the first
        // drain() at or after the given time. It does not count as pending
        // before that. It outlives close(): modules live on when Android
        // restarts the UI, so it runs after the next open(). Returns the id
        // for withdraw(), zero if the task was rejected.
        [[nodiscard]] uint64_t postAt(Clock::time_point when, Task task);
        // Any thread. Removes a postAt() task that is not due yet. One that has
        // joined the queue still runs, so the task must check for itself
        // whether it is wanted, as UiTimer does.
        void withdraw(uint64_t id);

        // App thread. How long the app loop may block without delaying a
        // postAt() task, at most limit. Zero while producers hold the lock.
        Clock::duration untilNextDue(Clock::duration limit) const;

        // Called by the app loop. Work posted during this batch waits for the
        // next pass. The deadline is checked before starting each task. Tasks
        // and their destructors run outside the lock and must return promptly.
        // Returns true when tasks may remain queued, so the caller should
        // drain again before blocking.
        bool drain(std::size_t maxTasks = 256, Clock::duration budget = kDefaultBudget);

        // App thread. Returns no sample if producers currently hold the lock.
        std::optional<Diagnostics> diagnostics() const;

        // Called by the app thread before UI teardown. Discards posted work,
        // keeps postAt() tasks and stops accepting tasks until opened on the
        // next UI lifetime.
        void close();

    private:
        enum class Rejection { EmptyTask, PostingDisabled, QueueFull, StaleGeneration, Count, None };

        struct Entry {
            Task task;
            Clock::time_point queuedAt;
            std::optional<Clock::time_point> due; // from postAt()
            uint64_t id = 0;                      // from postAt()
        };

        struct Delayed {
            uint64_t id;
            Task task;
        };

        // Unlocks, logs and returns false if the task is rejected.
        bool admit(std::unique_lock<std::mutex>& lock, const Task& task, std::size_t queued,
                   std::optional<uint64_t> expectedGeneration);
        void reportFailure(const char* reason);

        Now m_now = &Clock::now;
        mutable std::mutex m_mutex;
        std::thread::id m_uiThread;
        bool m_postingEnabled = false;
        std::atomic<uint64_t> m_generation{0};
        std::deque<Entry> m_tasks;
        std::multimap<Clock::time_point, Delayed> m_delayed; // tasks due at the same time stay in order
        uint64_t m_lastDelayedId = 0;
        Task m_wake;
        std::array<std::optional<Clock::time_point>, static_cast<std::size_t>(Rejection::Count)> m_nextRejectionLog{};
        // Queue counters are protected by m_mutex. Execution counters are
        // read and written only by the app thread.
        Diagnostics m_diagnostics;
        std::optional<Clock::time_point> m_nextFailureLog;
        uint64_t m_unloggedFailures = 0;
    };

    // Available to the core and source modules. Closed in headless mode.
    UiDispatcher& uiDispatcher();
}
