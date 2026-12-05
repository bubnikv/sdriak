#pragma once

#include <mutex>
#include <optional>
#include <utility>

// One pending snapshot for a consumer that can keep displaying its last
// value when a producer is busy. Publish complete records and keep work
// such as rendering outside the handoff.
template<class T>
class LatestValue {
public:
    enum class Read { Busy, Empty, Updated };

    void publish(T value) {
        std::optional<T> next(std::move(value));
        std::lock_guard lock(mutex);
        pending.swap(next);
    }

    bool tryTake(T& value) {
        return poll(value) == Read::Updated;
    }

    // An owner performing admission can yield on contention and still tell
    // when an uncontended mailbox has nothing new to apply.
    Read poll(T& value) {
        std::optional<T> next;
        {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock) { return Read::Busy; }
            if (!pending) { return Read::Empty; }
            next.swap(pending);
        }
        value = std::move(*next);
        return Read::Updated;
    }

    // Quiesce the previous producer before resetting for a new session.
    void clear() {
        std::optional<T> discarded;
        std::lock_guard lock(mutex);
        discarded.swap(pending);
    }

private:
    std::mutex mutex;
    std::optional<T> pending;
};
