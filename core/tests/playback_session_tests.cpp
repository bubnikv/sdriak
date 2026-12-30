#include "test_support.h"

#include <signal_path/playback_session.h>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
    using test_support::expect;
    using sources::PlaybackSession;
    using Events = std::vector<std::string>;

    // A source without hardware and a listener, in one ordered log.
    struct Fixture final : PlaybackSession::Receiver {
        Fixture() {
            handler.ctx = this;
            handler.handler = [](bool playing, void* ctx) {
                static_cast<Fixture*>(ctx)->events.push_back(playing ? "playing" : "ended");
            };
            session.onPlayingChanged.bindHandler(&handler);
        }
        void start() override {
            events.push_back("start");
            const auto callback = onStart; // it may replace itself
            if (callback) { callback(); }
        }
        void stop() override {
            events.push_back("stop");
            const auto callback = onStop;
            if (callback) { callback(); }
        }

        Events events;
        std::function<void()> onStart;
        std::function<void()> onStop;
        EventHandler<bool> handler;
        PlaybackSession session{*this};
    };

    void sourceThatPlaysAtOnce() {
        Fixture f;
        f.onStart = [&] { expect(f.session.starting(), "not starting while the source starts"); };
        f.session.play();
        f.session.play();
        expect(f.session.isPlaying() && f.session.requested(), "the source does not play");
        f.session.stop();
        f.session.stop();
        expect(!f.session.requested(), "Stop did not stop");
        expect(f.events == Events{"start", "playing", "ended", "stop"}, "wrong order, or a repeated Play or Stop acted");
    }

    void sourceThatDefers() {
        Fixture f;
        f.onStart = [&] { f.session.defer(); };
        f.session.confirm();
        f.session.play();
        expect(f.session.starting() && !f.session.isPlaying(), "a deferred play was shown as playing");
        f.session.confirm();
        f.session.confirm();
        expect(f.session.isPlaying(), "the confirmed play does not play");
        expect(f.events == Events{"start", "playing"}, "confirm acted without a pending play");

        f.session.stop();
        f.session.play();
        f.session.stop();
        f.session.confirm();
        expect(!f.session.requested(), "a late confirm revived a stopped play");
        expect(f.events == Events{"start", "playing", "ended", "stop", "start", "stop"}, "a play that never began was announced");
    }

    void failures() {
        Fixture f;
        f.onStart = [&] { f.session.defer(); };
        f.session.play();
        f.session.fail("no answer");
        expect(!f.session.requested() && f.session.failure() == "no answer", "the failure is not kept");
        expect(f.events == Events{"start", "stop"}, "the failed source was not stopped once");
        f.session.play();
        expect(f.session.failure().empty(), "a new play still shows the old failure");
        f.session.confirm();
        f.session.fail("lost");
        f.session.clearFailure();
        expect(f.session.failure().empty(), "the failure was not cleared");
    }

    // A source may give up before its start handler returns.
    void failureWhileStarting() {
        for (const bool deferred : {false, true}) {
            Fixture f;
            f.onStart = [&] {
                if (deferred) { f.session.defer(); }
                f.session.fail("no device");
            };
            f.session.play();
            expect(!f.session.requested(), "a source that failed to start is shown as playing");
            expect(f.session.failure() == "no device", "the reason was lost");
            expect(f.events == Events{"start", "stop"}, "a failed start was announced as playing");
        }
    }

    // The source is restarted before the first start handler returns.
    void playAgainWhileStarting() {
        Fixture f;
        f.onStart = [&] {
            f.onStart = [&] { f.session.defer(); };
            f.session.stop();
            f.session.play();
        };
        f.session.play();
        expect(f.session.starting(), "the first play confirmed the second");
    }

    // A driver may throw after its device already runs, and again when stopped.
    void startThatThrows() {
        for (const bool stopThrows : {false, true}) {
            Fixture f;
            f.onStart = [] { throw std::runtime_error("no such device"); };
            if (stopThrows) { f.onStop = [] { throw std::runtime_error("stop"); }; }
            f.session.play();
            expect(!f.session.requested(), "a start that throws left the play requested");
            expect(f.session.failure() == "no such device", "the reason of the exception is not shown");
            expect(f.events == Events{"start", "stop"}, "a start that throws left the source running");

            f.onStart = nullptr;
            f.session.play();
            expect(f.session.isPlaying() && f.session.failure().empty(), "no play after a start that threw");
        }
    }

    // An exception of a play that has already ended says nothing about the next.
    void startThatThrowsAfterItEnded() {
        Fixture f;
        f.onStart = [&] {
            f.onStart = nullptr;
            f.session.stop();
            f.session.play();
            throw std::runtime_error("late");
        };
        f.session.play();
        expect(f.session.isPlaying() && f.session.failure().empty(), "the first play ended the second");

        Fixture g;
        g.onStart = [&] {
            g.session.fail("no device");
            throw std::runtime_error("late");
        };
        g.session.play();
        expect(g.session.failure() == "no device", "the exception replaced the reason of the source");
        expect(g.events == Events{"start", "stop"}, "a failed source was stopped twice");
    }

    // Stopping the failed play starts another one, which goes on.
    void playAgainWhileFailing() {
        for (const bool throws : {false, true}) {
            Fixture f;
            f.onStart = [&] {
                if (throws) { throw std::runtime_error("no such device"); }
                f.session.fail("no device");
            };
            f.onStop = [&] {
                f.onStop = nullptr;
                f.onStart = nullptr;
                f.session.play();
            };
            f.session.play();
            expect(f.session.isPlaying() && f.session.failure().empty(), "a failed play ended the next one");
            expect(f.events == Events{"start", "stop", "start", "playing"}, "the next play was stopped");
        }
    }
}

int main() {
    return test_support::run("playback_session_tests", [] {
        sourceThatPlaysAtOnce();
        sourceThatDefers();
        failures();
        failureWhileStarting();
        playAgainWhileStarting();
        startThatThrows();
        startThatThrowsAfterItEnded();
        playAgainWhileFailing();
    });
}
