// The whole Network module and the main window's play state, without a window:
// Play must not wait for the connection, and a refused or lost connection must
// end it instead of leaving a silent source that shows as playing.
#include <utils/net.h> // before the Windows headers of the others

#include "test_support.h"

#include <core.h>
#include <gui/gui.h>
#include <gui/ui_dispatcher.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>

#include <cstdint>
#include <thread>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    std::shared_ptr<net::Listener> listenOnTestPort(int& port) {
        for (port = 24980; port < 24985; ++port) {
            try { return net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        throw std::runtime_error("could not reserve a loopback port");
    }

    // One pass of the app loop per 5 ms. False if Play ended before the limit.
    bool staysPlaying(std::chrono::milliseconds limit) {
        const auto deadline = Clock::now() + limit;
        while (Clock::now() < deadline) {
            sigpath::sourceManager.uiTick();
            if (!gui::mainWindow.playbackRequested()) { return false; }
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

    void play() {
        const auto begin = Clock::now();
        gui::mainWindow.setPlayState(true);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
        std::cout << "Play returned after " << took.count() << " ms\n";
        expect(took < 500ms, "Play waited for the connection");
    }

    void checkLostConnection(net::Listener& listener) {
        play();
        auto peer = listener.accept(nullptr, 2000);
        expect(bool(peer), "the module did not connect");
        expect(staysPlaying(300ms) && gui::mainWindow.isPlaying(), "a silent but open connection ended Play");
        peer->close();
        expect(!staysPlaying(2s), "still playing 2 s after the server closed the connection");

        // The next Play connects again.
        play();
        peer = listener.accept(nullptr, 2000);
        expect(peer && staysPlaying(300ms) && gui::mainWindow.isPlaying(), "Play after a lost connection failed");
        gui::mainWindow.setPlayState(false);
        expect(!gui::mainWindow.playbackRequested(), "Stop did not stop");
    }

    // The sender is gone before the app loop hears of the connection.
    void checkClosedConnection(net::Listener& listener) {
        int announced = 0;
        EventHandler<bool> handler{ [](bool, void* ctx) { ++*static_cast<int*>(ctx); }, &announced };
        auto& changed = sources::playbackSession().onPlayingChanged;
        play();
        auto peer = listener.accept(nullptr, 2000);
        expect(bool(peer), "the module did not connect");
        peer->close();
        std::this_thread::sleep_for(300ms);
        changed.bindHandler(&handler);
        const bool ended = !staysPlaying(2s);
        changed.unbindHandler(&handler);
        expect(ended, "still playing without a sender");
        expect(announced == 0, "a closed connection was announced as playing");
    }

    void checkRefusedConnection() {
        play();
        expect(!staysPlaying(7s), "playing without a connection");

        // The headless server hears the reason from its own tick.
        play();
        std::string reason;
        const auto deadline = Clock::now() + 7s;
        while (reason.empty() && Clock::now() < deadline) {
            reason = sigpath::sourceManager.serverTick().playbackError;
            std::this_thread::sleep_for(5ms);
        }
        expect(!reason.empty(), "the server was not told why");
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
            gui::mainWindow.setPlayState(false);
            return 1;
        }
    }
}

int main() {
    test_support::TemporaryDirectory root("network_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);

    gui::uiDispatcher().open(); // this is the UI thread

    int port = 0;
    auto listener = listenOnTestPort(port);
    test_support::writeFile(root.path / "network_source_config.json",
        ("{\"test\":{\"host\":\"127.0.0.1\",\"port\":" + std::to_string(port) +
         ",\"protocol\":\"TCP (Client)\",\"sampleType\":\"Int16\",\"samplerate\":48000}}").c_str());

    // Initialised but not started: selecting a source sets its rate and input.
    dsp::stream<dsp::complex_t> noInput;
    sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                             [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);

    _INIT_();
    auto* module = _CREATE_INSTANCE_("test");
    sigpath::sourceManager.selectSource("Network");
    int failures = report("lost connection", [&] { checkLostConnection(*listener); });
    failures += report("closed connection", [&] { checkClosedConnection(*listener); });
    listener->stop();
    failures += report("refused connection", checkRefusedConnection);
    _DELETE_INSTANCE_(module);
    _END_();
    gui::uiDispatcher().close();
    return failures ? 1 : 0;
}
