// The whole RTL-TCP module and the play state it reports to, without a window
// or the main window: Play is starting until the first IQ arrives, and a server
// that refuses, closes or is no RTL-TCP server ends it with a reason.
#include <utils/net.h> // before the Windows headers of the others

#include "test_support.h"

#include <core.h>
#include <gui/ui_dispatcher.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <thread>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using State = sources::PlaybackSession::State;
    using test_support::expect;

    auto& session = sources::playbackSession();

    std::shared_ptr<net::Listener> listenOnTestPort(int& port) {
        for (port = 25010; port < 25015; ++port) {
            try { return net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        throw std::runtime_error("could not reserve a loopback port");
    }

    // One pass of the app loop per 5 ms, until the state is reached.
    bool reaches(State state, std::chrono::milliseconds limit) {
        const auto deadline = Clock::now() + limit;
        while (session.state() != state && Clock::now() < deadline) {
            sigpath::sourceManager.uiTick();
            std::this_thread::sleep_for(5ms);
        }
        return session.state() == state;
    }

    std::shared_ptr<net::Socket> playAndAccept(net::Listener& listener) {
        session.play();
        expect(session.starting(), "Play did not wait for the server");
        auto peer = listener.accept(nullptr, 2000);
        expect(bool(peer), "the module did not connect");
        return peer;
    }

    void send(net::Socket& peer, const char* data, size_t size) {
        expect(peer.send(reinterpret_cast<const uint8_t*>(data), size) == int(size), "the fake server could not send");
    }

    void stream(net::Socket& peer) {
        send(peer, "RTL0\0\0\0\5\0\0\0\35", 12);
        expect(!reaches(State::Playing, 200ms) && session.starting(), "shown as playing before any IQ arrived");
        const std::vector<char> iq(65536, char(127));
        send(peer, iq.data(), iq.size());
        expect(reaches(State::Playing, 2s), "IQ did not confirm the play");
    }

    void checkPlay(net::Listener& listener) {
        auto peer = playAndAccept(listener);
        stream(*peer);
        session.stop();
        expect(session.state() == State::Stopped && session.failure().empty(), "Stop did not stop, or left a failure");

        // The next Play connects again.
        peer = playAndAccept(listener);
        stream(*peer);
        peer->close();
        expect(reaches(State::Stopped, 2s), "still playing 2 s after the server closed the connection");
        expect(!session.failure().empty(), "the lost connection has no reason");
    }

    void checkNoGreeting(net::Listener& listener) {
        auto peer = playAndAccept(listener);
        expect(session.failure().empty(), "a new play still shows the old failure");
        send(*peer, "not an RTL-TCP server", 21);
        expect(reaches(State::Stopped, 2s), "playing from a server without a greeting");
        expect(session.failure().find("Retry as Raw IQ") != std::string::npos, "Raw IQ was not offered");
    }

    void checkSourceChange(net::Listener& listener) {
        auto peer = playAndAccept(listener);
        stream(*peer);
        session.playLocked = true; // as left by a source that cannot play
        sigpath::sourceManager.selectSource("Other");
        expect(session.state() == State::Stopped, "selecting another source did not stop the play");
        sigpath::sourceManager.selectSource("RTL-TCP");
        expect(!session.playLocked, "Play stayed disabled");
    }

    void checkRefusedConnection() {
        session.play();
        expect(reaches(State::Stopped, 7s), "playing without a connection");
        expect(!session.failure().empty(), "the refused connection has no reason");
    }

    template <class Check>
    int report(const char* name, Check check) {
        try {
            check();
            std::cout << "PASS " << name << '\n';
            return 0;
        }
        catch (const std::exception& e) {
            std::cout << "FAIL " << name << ": " << e.what() << '\n';
            session.stop();
            return 1;
        }
    }
}

int main() {
    test_support::TemporaryDirectory root("rtl_tcp_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);

    gui::uiDispatcher().open(); // this is the UI thread

    int port = 0;
    auto listener = listenOnTestPort(port);
    test_support::writeFile(root.path / "rtl_tcp_config.json",
        ("{\"host\":\"127.0.0.1\",\"port\":" + std::to_string(port) + "}").c_str());

    // Reads the source's samples, as in the application.
    dsp::stream<dsp::complex_t> noInput;
    sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                             [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
    sigpath::iqFrontEnd.start();

    SourceManager::SourceHandler other;
    other.ctx = nullptr;
    other.selectHandler = other.deselectHandler = other.menuHandler = other.startHandler = other.stopHandler = [](void*) {};
    other.tuneHandler = [](double, void*) {};
    other.stream = &noInput;
    sigpath::sourceManager.registerSource("Other", &other);

    _INIT_();
    auto* module = _CREATE_INSTANCE_("test");
    sigpath::sourceManager.selectSource("RTL-TCP");
    int failures = report("play, stop and lost connection", [&] { checkPlay(*listener); });
    failures += report("no greeting", [&] { checkNoGreeting(*listener); });
    failures += report("source change", [&] { checkSourceChange(*listener); });
    listener->stop();
    failures += report("refused connection", checkRefusedConnection);
    sigpath::sourceManager.selectSource("Other");
    _DELETE_INSTANCE_(module);
    _END_();
    sigpath::iqFrontEnd.stop();
    sigpath::sourceManager.unregisterSource("Other");
    gui::uiDispatcher().close();
    return failures ? 1 : 0;
}
