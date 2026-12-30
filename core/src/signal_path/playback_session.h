#pragma once

#include <utils/event.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace sources {
    // Owns the application's play state: whether the selected source was asked
    // to play, whether it plays, and why the last play failed. The main window
    // shows it, sources report to it. Everything runs on the UI thread, except
    // isPlaying(). The headless server does not use it: it plays per client.
    class PlaybackSession {
    public:
        using Clock = std::chrono::steady_clock;
        // Starting: from play() until the source plays, fails or is stopped.
        enum class State { Stopped, Starting, Playing };

        // What the session starts and stops.
        struct Receiver {
            virtual ~Receiver() = default;
            virtual void start() = 0;
            virtual void stop() = 0;
        };

        explicit PlaybackSession(Receiver& receiver) : m_receiver(receiver) {}
        PlaybackSession(const PlaybackSession&) = delete;
        PlaybackSession& operator=(const PlaybackSession&) = delete;

        State state() const { return m_state.load(); }
        bool requested() const { return state() != State::Stopped; }
        bool starting() const { return state() == State::Starting; }
        // Any thread.
        bool isPlaying() const { return state() == State::Playing; }

        // Starts the receiver. It plays when its start returns, unless the
        // source has called defer(), fail() or stop() by then. An exception from
        // its start is a failure with that reason, and stops it.
        void play();
        // Announces the end of a play before it stops the receiver.
        void stop();

        // Reports of the source. A source that starts asynchronously defers
        // from its start handler, then confirms or fails.
        void defer();
        void confirm();
        // Stops the receiver, then shows the reason.
        void fail(std::string reason);

        // Why the last play failed, or "".
        const std::string& failure() const { return m_failure; }
        Clock::time_point failedAt() const { return m_failedAt; }
        void clearFailure() { m_failure.clear(); }

        // True when playing begins, false when it ends. A play that fails
        // before it began is not announced.
        Event<bool> onPlayingChanged;

        // Set by a selected source that cannot play yet: Play is disabled.
        bool playLocked = false;

    private:
        void startThrew(uint64_t attempt, const char* reason);
        void setFailure(uint64_t attempt, std::string reason);

        Receiver& m_receiver;
        std::atomic<State> m_state{State::Stopped};
        uint64_t m_attempt = 0; // tells a play from one started after it ended
        bool m_deferred = false;
        std::string m_failure;
        Clock::time_point m_failedAt{};
    };

    // The session of the selected source.
    PlaybackSession& playbackSession();

    // The frequency playbackSession() tunes the source to after starting it.
    // Without one, the source starts where it was tuned last.
    void setPlayFrequency(std::function<double()> frequency);
}
