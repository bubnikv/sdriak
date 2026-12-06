#include <signal_path/playback_request.h>

#include <core.h>
#include <gui/gui.h>

namespace sources {
    namespace {
        // Reports to the main window, which the headless server does not have.
        struct MainWindowReporter final : PlaybackRequest::Reporter {
            static bool headless() { return core::args["server"].b(); }
            void deferred() override {
                if (!headless()) { gui::mainWindow.deferPlaybackStart(); }
            }
            void confirmed() override {
                if (!headless()) { gui::mainWindow.confirmPlaybackStarted(); }
            }
            void failed(const std::string& reason) override {
                if (!headless()) { gui::mainWindow.reportPlaybackFailure(reason); }
            }
            void cleared() override {
                if (!headless()) { gui::mainWindow.clearPlaybackFailure(); }
            }
        };

        MainWindowReporter mainWindowReporter;
    }

    PlaybackRequest::PlaybackRequest(Clock::duration firstIqTimeout, Reporter* reporter)
        : m_firstIqTimeout(firstIqTimeout), m_reporter(reporter ? reporter : &mainWindowReporter) {}

    const char* PlaybackRequest::status() const {
        switch (m_stage) {
        case Stage::Idle: return nullptr;
        case Stage::Starting: return "Connecting...";
        case Stage::WaitingForIq: return "Waiting for IQ...";
        case Stage::Streaming: return "Streaming";
        }
        return nullptr;
    }

    bool PlaybackRequest::request() {
        if (requested()) { return false; }
        m_stage = Stage::Starting;
        m_reporter->deferred();
        return true;
    }

    void PlaybackRequest::startedStreaming(Clock::time_point now) {
        if (!starting()) { return; }
        m_stage = Stage::WaitingForIq;
        m_deadline = now + m_firstIqTimeout;
    }

    void PlaybackRequest::receivedIq() {
        if (!waitingForIq()) { return; }
        m_stage = Stage::Streaming;
        m_reporter->confirmed();
    }

    bool PlaybackRequest::overdue(Clock::time_point now) const {
        return waitingForIq() && now >= m_deadline;
    }

    bool PlaybackRequest::stop() {
        const bool wasRequested = requested();
        m_stage = Stage::Idle;
        return wasRequested;
    }

    void PlaybackRequest::reportFailure(const std::string& reason) const {
        m_reporter->failed(reason);
    }

    void PlaybackRequest::clearFailure() const {
        m_reporter->cleared();
    }
}
