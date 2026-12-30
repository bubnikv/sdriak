// The whole OpenWebRX+ module and the play state it reports to, without a
// window: Play is starting until the first IQ arrives, and a receiver that
// refuses, offers no IQ or closes ends it with a reason.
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

    // Answers a Play up to the request for IQ.
    Peer acceptPlay(Server& server) {
        expect(session.starting() && session.failure().empty(), "Play did not wait for the receiver, or shows an old failure");
        return serve([&] {
            auto peer = server.accept();
            peer.greet();
            expect(nlohmann::json::parse(peer.readText())["action"] == "start", "the module did not start the receiver");
            expect(nlohmann::json::parse(peer.readText())["params"]["mod"] == "iq", "the module did not request IQ");
            return peer;
        });
    }

    void stream(Peer& peer) {
        expect(session.starting(), "the play did not wait for the first IQ");
        peer.sendIq();
        expect(ticksUntil([] { return session.isPlaying(); }), "IQ did not confirm the play");
        expect(sigpath::iqFrontEnd.spectrumProvider() != nullptr, "the receiver's waterfall is not shown");
        expect(sigpath::tuningModel.centerLocked(), "the centre of a profile can be dragged away");
    }

    Peer playAndStream(Server& server) {
        session.play();
        auto peer = acceptPlay(server);
        stream(peer);
        return peer;
    }

    void expectClosed(Peer& peer) {
        uint8_t data[64];
        expect(waitFor([&] { peer.socket->recv(data, sizeof data, false, 25); return !peer.socket->isOpen(); }),
               "the module kept the connection");
    }

    void expectStopped(Peer& peer) {
        expect(session.state() == State::Stopped && session.failure().empty(), "the play did not stop, or left a failure");
        expect(sigpath::iqFrontEnd.spectrumProvider() == nullptr, "the receiver's waterfall stayed");
        expect(!sigpath::tuningModel.centerLocked(), "the centre stayed locked");
        expectClosed(peer);
    }

    void expectFailure(const char* reason) {
        expect(ticksUntil([] { return session.state() == State::Stopped; }), "still starting or playing after the failure");
        if (session.failure().find(reason) == std::string::npos) {
            throw std::runtime_error("the failure is \"" + session.failure() + "\", not \"" + reason + "\"");
        }
        expect(sigpath::iqFrontEnd.spectrumProvider() == nullptr, "the receiver's waterfall stayed after the failure");
        // The failed session is gone: nothing reports or starts again.
        expect(!ticksUntil([] { return session.requested(); }, 50ms), "the play began again by itself");
    }

    void checkPlay(Server& server) {
        session.play();
        auto peer = acceptPlay(server);
        expect(!ticksUntil([] { return !session.starting(); }, 200ms), "the play did not wait for the first IQ");
        stream(peer);
        session.stop();
        expectStopped(peer);

        peer = playAndStream(server);
        peer.socket->close();
        expectFailure("Disconnected by the server");

        // Stop while the receiver has not answered yet.
        session.play();
        peer = serve([&] { return server.accept(); });
        expect(session.starting(), "Play did not wait for the receiver");
        session.stop();
        expectStopped(peer);
    }

    void checkRefusals(Server& server) {
        session.play();
        serve([&] { server.accept().write("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n"); });
        expectFailure("blocks non-browser clients");

        session.play();
        auto peer = serve([&] {
            auto accepted = server.accept();
            accepted.greet(R"(["am","usb"])");
            return accepted;
        });
        expectFailure("does not offer the IQ mode");
        expectClosed(peer);

        peer = playAndStream(server);
        peer.send(1, R"({"type":"backoff","reason":"Too many clients"})");
        expectFailure("Too many clients");
        expectClosed(peer);
    }

    // The remote browser's Connect plays at once.
    void checkRemoteConnect(Server& server) {
        const auto handler = sigpath::remoteRegistry.handler(remote::RemoteKind::OpenWebRX);
        expect(handler.has_value(), "the module did not register with the remote browser");
        remote::RemoteEntry entry;
        entry.kind = remote::RemoteKind::OpenWebRX;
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
        sigpath::sourceManager.selectSource("OpenWebRX+");
    }

    void checkDisable(Server& server, ModuleManager::Instance& module) {
        auto peer = playAndStream(server);
        module.disable();
        expectStopped(peer);
        module.enable();
    }

    void checkDelete(Server& server, ModuleManager::Instance* module) {
        auto peer = playAndStream(server);
        _DELETE_INSTANCE_(module);
        expectStopped(peer);
        expect(!sigpath::remoteRegistry.hasHandler(remote::RemoteKind::OpenWebRX), "the remote browser still calls the module");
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
    test_support::TemporaryDirectory root("owrx_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);

    gui::uiDispatcher().open(); // this is the UI thread

    Server server(25140);
    test_support::writeFile(root.path / "openwebrx_source_config.json", ("{\"url\":\"" + server.url() + "\"}").c_str());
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
    sigpath::sourceManager.selectSource("OpenWebRX+");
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
