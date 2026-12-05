#include "spectran_session.h"
#include "test_support.h"

#include <array>
#include <thread>

namespace {
    using namespace std::chrono_literals;
    using namespace spectran;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    constexpr Rate rate{48000, 1, L"test clock", L"Full"};

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        for (;;) {
            if (ready()) { return true; }
            if (Clock::now() >= deadline) { return false; }
            std::this_thread::sleep_for(2ms);
        }
    }

    enum class Read { Empty, Data, ZeroSamples, Fault };

    struct Fixture {
        std::atomic<bool> scanStarted{false}, releaseScan{false}, holdStart{false};
        std::atomic<int> starts{0}, stops{0}, reads{0}, consumes{0}, destroyed{0};
        std::atomic<bool> wrongThread{false};
        std::atomic<double> latestFrequency{0.0};
        std::atomic<Read> read{Read::Empty};
    };

    class FakeBackend : public Backend {
    public:
        explicit FakeBackend(std::shared_ptr<Fixture> fixture) : fixture(std::move(fixture)) {}
        ~FakeBackend() override { checkThread(); ++fixture->destroyed; }

        std::vector<DeviceInfo> scan() override {
            checkThread();
            fixture->scanStarted = true;
            waitFor([&] { return fixture->releaseScan.load(); });
            return {{"A", L"A"}, {"B", L"B"}};
        }

        std::vector<Rate> rates(const std::wstring&) override { checkThread(); return {rate}; }

        RefBounds start(const std::wstring&, const Rate&, const Settings& settings,
                        const std::function<bool()>&) override {
            checkThread();
            ++fixture->starts;
            // A synchronous vendor call can remain busy after retirement.
            waitFor([&] { return !fixture->holdStart; });
            return apply(settings);
        }

        RefBounds apply(const Settings& settings) override {
            checkThread();
            fixture->latestFrequency = settings.frequency;
            return settings.amp ? RefBounds{-40.0f, 0.0f, 1.0f} : RefBounds{};
        }

        std::optional<Packet> nextPacket() override {
            checkThread();
            const auto request = fixture->read.exchange(Read::Empty);
            if (request == Read::Empty) { return std::nullopt; }
            ++fixture->reads;
            if (request == Read::Fault) { throw std::runtime_error("Simulated Spectran unplug"); }
            return Packet{samples.data(), request == Read::ZeroSamples ? size_t(0) : samples.size() / 2};
        }

        void consumePacket() override { checkThread(); ++fixture->consumes; }
        void stop() noexcept override { checkThread(); ++fixture->stops; }

    private:
        void checkThread() const {
            if (std::this_thread::get_id() != owner) { fixture->wrongThread = true; }
        }

        const std::thread::id owner = std::this_thread::get_id();
        const std::shared_ptr<Fixture> fixture;
        const std::array<float, 20> samples{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
    };

    struct TestSession {
        std::shared_ptr<Fixture> fixture = std::make_shared<Fixture>();
        std::shared_ptr<Session::Stream> output = std::make_shared<Session::Stream>(4);
        std::shared_ptr<Session> session = Session::open(output, [fixture = fixture] { return std::make_unique<FakeBackend>(fixture); }, 350ms);

        ~TestSession() {
            fixture->releaseScan = true;
            fixture->holdStart = false;
            session->retire();
        }
    };

    void testSession() {
        TestSession test;
        auto& session = *test.session;
        auto& fixture = *test.fixture;
        session.discover("B", true);
        expect(waitFor([&] { return fixture.scanStarted.load(); }), "the SDK did not receive the background scan");
        const auto discovery = session.discover("A", false);
        expect(!session.takeCatalogue(), "a scan completed while the SDK was stalled");
        fixture.releaseScan = true;
        std::optional<Session::Catalogue> catalogue;
        expect(waitFor([&] { catalogue = session.takeCatalogue(); return bool(catalogue); }), "the scan did not publish its catalogue");
        expect(catalogue->generation == discovery && catalogue->selected == 0 && catalogue->rates.size() == 1,
               "an older device selection reached the owner");

        fixture.holdStart = true;
        session.play(L"A", rate, {});
        expect(waitFor([&] { return fixture.starts == 1; }), "the SDK did not open the first capture");
        const auto begin = Clock::now();
        session.stop();
        const auto active = session.play(L"B", rate, {});
        expect(Clock::now() - begin < 100ms && fixture.starts == 1, "Stop or retry joined the stalled SDK call");
        fixture.holdStart = false;
        expect(waitFor([&] { return fixture.starts == 2 && fixture.stops >= 1; }), "the replacement raced the first device close");
        auto state = session.takePlayback();
        expect(!state || state->generation == active, "cancelled Start changed the replacement state");

        fixture.read = Read::ZeroSamples;
        expect(waitFor([&] { return fixture.consumes == 1; }), "an empty SDK packet was left queued");
        state = session.takePlayback();
        expect(!state || !state->streaming, "a zero-length packet confirmed Play");

        Settings live;
        live.frequency = 114e6;
        live.amp = true;
        session.update(live);
        expect(waitFor([&] { return fixture.latestFrequency == live.frequency; }), "the worker lost a live tune");
        fixture.read = Read::Data;
        for (int sample = 0; sample < 10;) {
            const int count = test.output->read_for(1s);
            expect(count == std::min(4, 10 - sample), "the SDK packet was not split into stream-sized chunks");
            expect(test.output->readBuf[0].re == 2 * sample, "split IQ was reordered");
            sample += count;
            test.output->flush();
        }
        expect(waitFor([&] { state = session.takePlayback(); return state && state->streaming; }), "the first IQ did not admit Play");
        expect(state->generation == active && state->reference.minimum == -40.0f && waitFor([&] { return fixture.consumes == 2; }),
               "IQ status lost reference bounds or consumed the packet more than once");

        fixture.read = Read::Data;
        expect(waitFor([&] { return fixture.reads == 3; }), "the blocked writer test did not reach the SDK");
        expect(test.output->read_for(1s) == 4, "the stalled consumer did not receive its first block");
        std::this_thread::sleep_for(20ms);
        expect(fixture.consumes == 2, "the producer bypassed DSP backpressure");
        session.stop();
        expect(waitFor([&] { return fixture.stops == 2 && fixture.consumes == 3; }), "Stop left a device blocked in a DSP write");
        test.output->flush();

        const auto timeout = session.play(L"A", rate, {});
        expect(waitFor([&] { state = session.takePlayback(); return state && !state->error.empty(); }), "empty IQ did not time out");
        expect(state->generation == timeout && state->error.find("Timed out") != std::string::npos && fixture.stops == 3,
               "first-IQ timeout did not close the capture");

        const auto unplugged = session.play(L"A", rate, {});
        fixture.read = Read::Fault;
        expect(waitFor([&] { state = session.takePlayback(); return state && !state->error.empty(); }), "a read error was not reported");
        expect(state->generation == unplugged && state->error == "Simulated Spectran unplug", "the read error lost its generation");
        session.retire();
        expect(waitFor([&] { return fixture.destroyed == 1; }) && !fixture.wrongThread, "SDK teardown ran on another thread");
    }
}

int main() { return test_support::run("Spectran session", testSession); }
