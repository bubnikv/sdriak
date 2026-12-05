#include <spot_session.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <iostream>

using namespace std::chrono_literals;

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    void waitFor(const std::function<bool()>& ready, const char* message) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!ready()) {
            check(std::chrono::steady_clock::now() < deadline, message);
            std::this_thread::sleep_for(2ms);
        }
    }

    struct ProviderFixture {
        std::atomic<int> starts{0};
        std::atomic<int> stopping{0};
        std::atomic<bool> mayStop{false};
    };

    class TestProvider : public SpotProvider {
    public:
        explicit TestProvider(ProviderFixture& fixture) : fixture(fixture) {}

        void start() override {
            const int run = ++fixture.starts;
            const auto now = std::chrono::system_clock::now();
            if (run == 1) {
                for (int i = 0; i < 3000; ++i) {
                    addSpot({"Call" + std::to_string(i), "", 1000.0 + i, now, "", ""});
                }
                addSpot({"Old", "", 5004, now - 3h, "", ""});
                addSpot({"Moved", "", 5000, now - 1s, "", ""});
                addSpot({"Moved", "", 5001, now, std::string(800, 'x'), ""});
                addSpot({"Moved", "", 5002, now - 2s, "", ""});
                addSpot({"Expiring display", "", 6000, now - 1min + 2s, "", ""});
            } else {
                addSpot({"New run", "", 5003, now, "", ""});
            }
        }

        void requestStop() override {}

        void stop() override {
            ++fixture.stopping;
            waitFor([&] { return fixture.mayStop.load(); }, "The test never released the retiring provider");
            addSpot({"Late report", "", 5005, std::chrono::system_clock::now(), "", ""});
        }

    private:
        ProviderFixture& fixture;
    };

    struct LiveFixture {
        std::atomic<int> starts{0};
        std::atomic<bool> publish{false};
    };

    class LiveProvider : public SpotProvider {
    public:
        explicit LiveProvider(LiveFixture& fixture) : fixture(fixture) {}

        void start() override {
            const int run = ++fixture.starts;
            reporter = std::thread([this, run] {
                while (!cancelled && !fixture.publish) { std::this_thread::sleep_for(2ms); }
                if (!cancelled) {
                    addSpot({run == 1 ? "Live report" : "Replacement report", "",
                             7000, std::chrono::system_clock::now(), "", ""});
                }
            });
        }

        void requestStop() override { cancelled = true; }

        void stop() override {
            requestStop();
            reporter.join();
        }

    private:
        LiveFixture& fixture;
        std::atomic<bool> cancelled{false};
        std::thread reporter;
    };
}

int main() {
    ProviderFixture fixture;
    LiveFixture live;
    SpotSession::Factories factories{};
    factories[0] = [&] { return std::make_unique<TestProvider>(fixture); };
    factories[1] = [&] { return std::make_unique<LiveProvider>(live); };
    SpotSession session(std::move(factories), 2h);
    SpotSession::Sources sources{};
    sources[0] = {true, 1, 0};
    sources[1] = {true, 1, 0};
    session.setSources(sources);

    auto request = [&](double low, double high) {
        waitFor([&] { return session.requestView({low, high, 1h}); }, "Could not publish a view range");
    };

    SpotSession::View view;
    request(1000, 3999);
    waitFor([&] {
        return session.takeView(view) && view.size() == SpotSession::MaxCandidates;
    }, "The burst did not produce a bounded view");
    check(view.front().spot.frequency == 1000 && view.back().spot.frequency == 3999,
          "The candidate cap clipped one side of the band");
    check(std::is_sorted(view.begin(), view.end(), [](const auto& a, const auto& b) {
        return a.spot.frequency < b.spot.frequency;
    }), "Candidates were not ordered by frequency");

    waitFor([&] { return session.requestView({6000, 6001, 1min}); }, "Could not set the display lifetime");
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.label == "Expiring display";
    }, "The expiring spot was never displayed");
    waitFor([&] { return session.takeView(view) && view.empty(); }, "A quiet view was not refreshed after expiration");

    request(5000, 5006);
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.frequency == 5001;
    }, "The latest callsign report did not replace the old frequencies");
    check(view.front().spot.label == "Moved" && view.front().spot.comment.size() == 256,
          "The view lost the report or forwarded unbounded tooltip text");

    waitFor([&] { return session.requestView({5000, 5006, 4h}); }, "Could not extend the display lifetime");
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.label == "Moved";
    }, "The hard retention limit allowed an expired spot to return");

    // Stop one provider while its accepted reports are still visible.
    sources[0] = {false, 2, 0};
    session.setSources(sources);
    waitFor([&] { return fixture.stopping == 1; }, "The background stop did not run");
    request(1000, 1050);
    waitFor([&] {
        return session.takeView(view) && view.size() == 51 && view.back().spot.frequency == 1050;
    }, "A stopping provider blocked a new view of accepted spots");

    live.publish = true;
    request(7000, 7001);
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.label == "Live report";
    }, "A stopping provider blocked a fresh report from another provider");

    sources[1] = {true, 2, 1};
    session.setSources(sources);
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.label == "Replacement report";
    }, "A stopping provider blocked another provider from restarting");
    check(live.starts == 2, "The independent replacement did not start once");

    request(5000, 5006);
    fixture.mayStop = true;
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.label == "Moved";
    }, "Stop lost accepted spots or exposed a callback from the retired run");

    // A disable/re-enable may be coalesced, but its visibility epoch persists.
    sources[0] = {false, 2, 1};
    session.setSources(sources);
    sources[0] = {true, 3, 1};
    session.setSources(sources);
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 &&
               view.front().spot.label == "New run" && view.front().visibility == 1;
    }, "A provider restart restored a stale or disabled report");
    check(fixture.starts == 2, "A provider was started twice for the same activation");

    fixture.mayStop = false;
    sources[0] = {false, 4, 2};
    session.setSources(sources);
    waitFor([&] { return fixture.stopping == 2; }, "The second stop did not run");
    sources[0] = {true, 5, 2};
    session.setSources(sources);
    request(7000, 7001);
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 && view.front().spot.label == "Replacement report";
    }, "A queued restart blocked view publication");
    check(fixture.starts == 2, "A replacement started before its previous run joined");
    request(5000, 5006);
    fixture.mayStop = true;
    waitFor([&] {
        return session.takeView(view) && view.size() == 1 &&
               view.front().spot.label == "New run" && view.front().visibility == 2;
    }, "Re-enabling during a slow stop lost the replacement provider");
    check(fixture.starts == 3, "The replacement provider did not start once");
    return 0;
}
