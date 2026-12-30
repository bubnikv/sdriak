#pragma once

#include <utils/first_iq_timeout.h>

#include <chrono>
#include <string>

namespace sources {
    // The Play request of a source that starts asynchronously, from Play
    // until its first IQ arrives. The source owns it and calls it from its
    // owner thread: the UI thread, or the control thread of the headless
    // server. Each step is reported to the PlaybackSession, except headless.
    class PlaybackRequest {
    public:
        using Clock = std::chrono::steady_clock;
        // Starting: requested, the receiver is not yet asked to stream.
        // WaitingForIq: asked to stream, the first IQ is due by the deadline.
        enum class Stage { Idle, Starting, WaitingForIq, Streaming };

        // Receives the reports. The default reports to playbackSession().
        struct Reporter {
            virtual ~Reporter() = default;
            virtual void deferred() = 0;
            virtual void confirmed() = 0;
            virtual void failed(const std::string& reason) = 0;
            virtual void cleared() = 0;
        };

        explicit PlaybackRequest(Clock::duration firstIqTimeout = kFirstIqTimeout, Reporter* reporter = nullptr);

        Stage stage() const { return m_stage; }
        bool requested() const { return m_stage != Stage::Idle; }
        bool starting() const { return m_stage == Stage::Starting; }
        bool waitingForIq() const { return m_stage == Stage::WaitingForIq; }
        bool streaming() const { return m_stage == Stage::Streaming; }
        // Asked to stream, whether or not IQ has arrived.
        bool started() const { return waitingForIq() || streaming(); }
        // Status text for a requested play, or nullptr when idle.
        const char* status() const;

        // Play. The PlaybackSession is starting until this is confirmed
        // or fails. False when a play is already requested.
        bool request();
        // The receiver was asked to stream. Starts the first-IQ deadline.
        void startedStreaming(Clock::time_point now = Clock::now());
        // The first IQ arrived: confirms the play while waiting for it.
        void receivedIq();
        // Waiting for IQ and past the deadline.
        bool overdue(Clock::time_point now = Clock::now()) const;
        // Ends the request without a report. Returns whether a play was
        // requested, so a failure path can report it after its cleanup.
        bool stop();

        // Shows the failure of a requested play. The PlaybackSession stops
        // playback, which calls the source's stop handler, so call this
        // after the source has released its session.
        void reportFailure(const std::string& reason) const;
        // Hides a failure still shown, e.g. when the user starts over.
        void clearFailure() const;

    private:
        const Clock::duration m_firstIqTimeout;
        Reporter* const m_reporter;
        Stage m_stage = Stage::Idle;
        Clock::time_point m_deadline{};
    };
}
