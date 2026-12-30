// The whole UberSDR module and the play state it reports to, without a window:
// Play is starting until the first IQ arrives, and a receiver that refuses,
// offers no usable IQ mode or closes ends it with a reason.
#include "fake_receiver.h"

#include <core.h>
#include <gui/remote/registry.h>
#include <gui/ui_dispatcher.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>

#include <future>
#include <iostream>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace fake_receiver;
    using State = sources::PlaybackSession::State;

    auto& session = sources::playbackSession();

    // One pass of the app loop per 5 ms, until the predicate holds.
    template <class Predicate>
    bool ticksUntil(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) {
            sigpath::sourceManager.uiTick();
            std::this_thread::sleep_for(5ms);
        }
        return ready();
    }

    // The receiver's side runs beside the app loop.
    template <class Script>
    auto serve(Script script) {
        auto result = std::async(std::launch::async, std::move(script));
        while (result.wait_for(0s) != std::future_status::ready) {
            sigpath::sourceManager.uiTick();
            std::this_thread::sleep_for(5ms);
        }
        return result.get();
    }

    // The two sockets of a play: IQ and spectrum.
    struct Peer {
        Request iq, spectrum;
    };

    // Answers a Play up to the first IQ.
    Peer acceptPlay(Listener& server) {
        expect(session.starting() && session.failure().empty(), "Play did not wait for the receiver, or shows an old failure");
        return serve([&] {
            const auto admission = server.accept();
            expect(admission.contains("POST /connection "), "Play skipped admission");
            admission.admit();
            Peer peer{server.accept(), server.accept()};
            if (peer.iq.contains("/ws/user-spectrum")) { std::swap(peer.iq, peer.spectrum); }
            expect(peer.iq.contains("mode=iq48"), "the module did not request IQ");
            peer.iq.upgrade();
            peer.spectrum.upgrade();
            return peer;
        });
    }

    void stream(Peer& peer) {
        expect(session.starting(), "the play did not wait for the first IQ");
        peer.iq.sendIq(48000);
        expect(ticksUntil([] { return session.isPlaying(); }), "IQ did not confirm the play");
    }

    Peer playAndStream(Listener& server) {
        session.play();
        auto peer = acceptPlay(server);
        stream(peer);
        return peer;
    }

    void expectClosed(Request& request) {
        uint8_t data[64];
        expect(waitFor([&] { request.peer->recv(data, sizeof data, false, 25); return !request.peer->isOpen(); }),
               "the module kept a connection");
    }

    void expectStopped(Peer& peer) {
        expect(session.state() == State::Stopped && session.failure().empty(), "the play did not stop, or left a failure");
        expectClosed(peer.iq);
        expectClosed(peer.spectrum);
    }

    void expectFailure(const char* reason) {
        expect(ticksUntil([] { return session.state() == State::Stopped; }), "still starting or playing after the failure");
        if (session.failure().find(reason) == std::string::npos) {
            throw std::runtime_error("the failure is \"" + session.failure() + "\", not \"" + reason + "\"");
        }
        // The failed session is gone: nothing reports or starts again.
        expect(!ticksUntil([] { return session.requested(); }, 50ms), "the play began again by itself");
    }

    void checkPlay(Listener& server) {
        session.play();
        auto peer = acceptPlay(server);
        expect(!ticksUntil([] { return !session.starting(); }, 200ms), "the play did not wait for the first IQ");
        stream(peer);
        session.stop();
        expectStopped(peer);

        peer = playAndStream(server);
        peer.iq.peer->close();
        expectFailure("Disconnected by the server");
        expectClosed(peer.spectrum);

        // Stop while the receiver has not admitted the client yet.
        session.play();
        auto pending = serve([&] { return server.accept(); });
        expect(session.starting(), "Play did not wait for the admission");
        session.stop();
        expect(session.state() == State::Stopped && session.failure().empty(), "Stop did not stop, or left a failure");
        expectClosed(pending);
    }

    void checkRefusals(Listener& server) {
        const auto refuse = [&](const std::string& json, const std::string& status, const char* reason) {
            session.play();
            serve([&] { server.accept().admit(json, status); });
            expectFailure(reason);
        };
        refuse(R"({"allowed":false,"reason":"Too many users"})", "200 OK", "Too many users");
        refuse("{}", "403 Forbidden", "wrong password");
        refuse(R"({"allowed":true,"allowed_iq_modes":["iq12"],"vfos":1})", "200 OK", "no supported IQ mode");
    }

    // The remote browser's Connect plays at once.
    void checkRemoteConnect(Listener& server) {
        const auto handler = sigpath::remoteRegistry.handler(remote::RemoteKind::UberSDR);
        expect(handler.has_value(), "the module did not register with the remote browser");
        remote::RemoteEntry entry;
        entry.kind = remote::RemoteKind::UberSDR;
        entry.target.scheme = "http";
        entry.target.host = "127.0.0.1";
        entry.target.port = server.port;
        handler->connect(entry);
        auto peer = acceptPlay(server);
        stream(peer);

        session.stop(); // as the remote browser does before another source
        sigpath::sourceManager.selectSource("Other");
        expectStopped(peer);
        expect(!session.playLocked, "Play is locked for the next source");
        sigpath::sourceManager.selectSource("UberSDR");
    }

    void checkDisable(Listener& server, ModuleManager::Instance& module) {
        auto peer = playAndStream(server);
        module.disable();
        expectStopped(peer);
        module.enable();
    }

    void checkDelete(Listener& server, ModuleManager::Instance* module) {
        auto peer = playAndStream(server);
        _DELETE_INSTANCE_(module);
        expectStopped(peer);
        expect(!sigpath::remoteRegistry.hasHandler(remote::RemoteKind::UberSDR), "the remote browser still calls the module");
    }

    template <class Check>
    int report(const char* name, Check check) {
        const auto begin = Clock::now();
        try {
            check();
            const auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
            std::cout << "PASS " << name << " (" << spent.count() << " ms)\n";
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
    test_support::TemporaryDirectory root("ubersdr_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);

    gui::uiDispatcher().open(); // this is the UI thread

    Listener server(25160);
    test_support::writeFile(root.path / "ubersdr_source_config.json", ("{\"url\":\"" + server.url() + "\"}").c_str());
    // The module records the receivers it connected to.
    core::configManager.setPath((root.path / "config.json").string());
    core::configManager.load(json::object());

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
    sigpath::sourceManager.selectSource("UberSDR");
    int failures = report("play, stop and lost connection", [&] { checkPlay(server); });
    failures += report("refusals", [&] { checkRefusals(server); });
    failures += report("remote browser, source change", [&] { checkRemoteConnect(server); });
    failures += report("disabled module", [&] { checkDisable(server, *module); });
    failures += report("deleted module", [&] { checkDelete(server, module); });
    _END_();
    core::configManager.shutdown();
    sigpath::iqFrontEnd.stop();
    sigpath::sourceManager.unregisterSource("Other");
    gui::uiDispatcher().close();
    return failures ? 1 : 0;
}
