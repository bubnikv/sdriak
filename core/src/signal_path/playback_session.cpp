#include <signal_path/playback_session.h>

#include <signal_path/signal_path.h>
#include <utils/flog.h>

#include <exception>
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
        catch (const std::exception& e) {
            startThrew(attempt, e.what());
            return;
        }
        catch (...) {
            startThrew(attempt, "Unknown error");
            return;
        }
        if (attempt == m_attempt && !m_deferred) { confirm(); }
    }

    void PlaybackSession::startThrew(uint64_t attempt, const char* reason) {
        flog::error("Starting the source failed: {}", reason);
        // The attempt may have ended before it threw, or a newer one may run.
        if (attempt != m_attempt || !requested()) { return; }
        try {
            stop();
        }
        catch (...) {
            flog::error("Stopping the source failed too");
        }
        setFailure(attempt, reason);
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
        const auto attempt = m_attempt;
        stop();
        setFailure(attempt, std::move(reason));
    }

    void PlaybackSession::setFailure(uint64_t attempt, std::string reason) {
        // Stopping may have started a newer play, which has not failed.
        if (attempt != m_attempt) { return; }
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
