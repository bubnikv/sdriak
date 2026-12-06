#include "test_support.h"

#include <signal_path/playback_request.h>
#include <string>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using test_support::expect;
    using sources::PlaybackRequest;
    using Stage = PlaybackRequest::Stage;

    struct Recorder final : PlaybackRequest::Reporter {
        void deferred() override { events.push_back("deferred"); }
        void confirmed() override { events.push_back("confirmed"); }
        void failed(const std::string& reason) override { events.push_back("failed: " + reason); }
        void cleared() override { events.push_back("cleared"); }
        std::vector<std::string> events;
    };

    void playConfirmsOnFirstIq() {
        Recorder ui;
        PlaybackRequest playback(10s, &ui);
        expect(!playback.requested() && playback.status() == nullptr, "a new request was not idle");
        expect(playback.request(), "Play was not accepted");
        expect(!playback.request(), "a second Play was accepted while the first was pending");
        expect(playback.starting() && std::string(playback.status()) == "Connecting...", "Play did not start connecting");

        playback.receivedIq();
        expect(playback.starting(), "IQ before the receiver was asked to stream confirmed the play");

        const PlaybackRequest::Clock::time_point t0{};
        playback.startedStreaming(t0);
        expect(playback.waitingForIq() && playback.started(), "streaming request did not wait for IQ");
        expect(!playback.overdue(t0 + 9s), "the deadline expired early");
        playback.receivedIq();
        expect(playback.streaming() && std::string(playback.status()) == "Streaming", "IQ did not confirm the play");
        expect(!playback.overdue(t0 + 11s), "a confirmed play became overdue");
        expect(ui.events == std::vector<std::string>{"deferred", "confirmed"}, "unexpected reports for a confirmed play");

        expect(playback.stop() && !playback.requested(), "Stop did not end the play");
        expect(!playback.stop(), "a second Stop reported a requested play");
        expect(ui.events.size() == 2, "Stop reported to the main window");
    }

    void missingIqBecomesOverdue() {
        Recorder ui;
        PlaybackRequest playback(10s, &ui);
        const PlaybackRequest::Clock::time_point t0{};
        playback.request();
        playback.startedStreaming(t0);
        playback.startedStreaming(t0 + 5s);
        expect(!playback.overdue(t0 + 9s) && playback.overdue(t0 + 10s), "the deadline did not start at the first stream request");

        const bool wasRequested = playback.stop();
        if (wasRequested) { playback.reportFailure("no IQ"); }
        playback.clearFailure();
        expect(ui.events == std::vector<std::string>{"deferred", "failed: no IQ", "cleared"},
               "failure was not reported after Stop");
    }
}

int main() {
    return test_support::run("playback_request_tests", [] {
        playConfirmsOnFirstIq();
        missingIqBecomesOverdue();
    });
}
