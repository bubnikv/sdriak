#include <signal_path/playback_session.h>

#include <signal_path/signal_path.h>

#include <utility>

namespace sources {
    void PlaybackSession::play() {
        if (requested()) { return; }
        const auto attempt = ++m_attempt;
        m_deferred = false;
        m_failure.clear();
        m_state = State::Starting;
        try {
            m_receiver.start();
        }
        catch (...) {
            if (attempt == m_attempt) { m_state = State::Stopped; }
            throw;
        }
        if (attempt == m_attempt && !m_deferred) { confirm(); }
    }

    void PlaybackSession::stop() {
        const auto ended = m_state.exchange(State::Stopped);
        if (ended == State::Stopped) { return; }
        if (ended == State::Playing) { onPlayingChanged.emit(false); }
        m_receiver.stop();
    }

    void PlaybackSession::defer() {
        m_deferred = true;
    }

    void PlaybackSession::confirm() {
        if (!starting()) { return; }
        m_state = State::Playing;
        onPlayingChanged.emit(true);
    }

    void PlaybackSession::fail(std::string reason) {
        stop();
        m_failure = std::move(reason);
        m_failedAt = Clock::now();
    }

    namespace {
        struct SelectedSource final : PlaybackSession::Receiver {
            void start() override {
                sigpath::iqFrontEnd.flushInputBuffer();
                sigpath::sourceManager.start();
                if (frequency) { sigpath::sourceManager.tune(frequency()); }
            }
            void stop() override {
                sigpath::sourceManager.stop();
                sigpath::iqFrontEnd.flushInputBuffer();
            }
            std::function<double()> frequency;
        };

        // Function-local: gui::mainWindow uses the session from its constructor.
        SelectedSource& selectedSource() {
            static SelectedSource source;
            return source;
        }
    }

    PlaybackSession& playbackSession() {
        static PlaybackSession session(selectedSource());
        return session;
    }

    void setPlayFrequency(std::function<double()> frequency) {
        selectedSource().frequency = std::move(frequency);
    }
}
