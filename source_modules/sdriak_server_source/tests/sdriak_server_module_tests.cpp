// The whole SDRIAK Server module and the play state it reports to, without a
// window or the main window: Play is locked while disconnected, starting until
// the first IQ arrives, and ends with a reason when the server fails.
#include "fake_server.h"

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
    using namespace fake_server;
    using State = sources::PlaybackSession::State;

    constexpr uint32_t kCapabilities = SERVER_PROTOCOL_CAP_SOURCE_ERROR | SERVER_PROTOCOL_CAP_MENU_INVALIDATION
                                       | SERVER_PROTOCOL_CAP_RECOVERABLE_SOURCE_ERROR;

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

    bool reaches(State state) {
        return ticksUntil([&] { return session.state() == state; });
    }

    // The server's side runs beside the app loop.
    template <class Script>
    auto serve(Script script) {
        auto result = std::async(std::launch::async, std::move(script));
        while (result.wait_for(0s) != std::future_status::ready) {
            sigpath::sourceManager.uiTick();
            std::this_thread::sleep_for(5ms);
        }
        return result.get();
    }

    // The remote browser's Connect.
    void connect(const Fixture& server) {
        const auto handler = sigpath::remoteRegistry.handler(remote::RemoteKind::SDRIAKServer);
        expect(handler.has_value(), "the module did not register with the remote browser");
        remote::RemoteEntry entry;
        entry.kind = remote::RemoteKind::SDRIAKServer;
        entry.target.host = "127.0.0.1";
        entry.target.port = server.port;
        handler->connect(entry);
    }

    void greet(Peer& peer) {
        peer.greet(true, kCapabilities);
        peer.expectCommand(COMMAND_SET_SAMPLE_TYPE);
        peer.expectCommand(COMMAND_SET_COMPRESSION);
    }

    Peer acceptConnection(Fixture& server) {
        auto peer = serve([&] {
            auto accepted = server.accept();
            greet(accepted);
            return accepted;
        });
        expect(ticksUntil([] { return !session.playLocked; }), "Play stayed locked on a connected server");
        return peer;
    }

    // Answers a Play up to START and returns its playback ID.
    uint64_t acceptPlay(Peer& peer) {
        return serve([&] {
            peer.expectCommand(COMMAND_SET_FREQUENCY);
            peer.ack(COMMAND_SET_FREQUENCY);
            const auto payload = peer.expectCommand(COMMAND_START);
            uint64_t id = 0;
            expect(payload.size() == sizeof id, "START carries no playback ID");
            std::memcpy(&id, payload.data(), sizeof id);
            peer.expectCommand(COMMAND_GET_UI);
            peer.ack(COMMAND_GET_UI);
            return id;
        });
    }

    void stream(Peer& peer) {
        expect(session.starting(), "the play did not wait for the first IQ");
        peer.sendIq();
        expect(reaches(State::Playing), "IQ did not confirm the play");
    }

    void expectStop(Peer& peer) {
        serve([&] {
            peer.expectCommand(COMMAND_STOP);
            peer.expectCommand(COMMAND_GET_UI);
            peer.ack(COMMAND_GET_UI);
        });
    }

    void expectClosed(Peer& peer) {
        uint8_t data;
        expect(waitFor([&] { peer.socket->recv(&data, 1, false, 25); return !peer.socket->isOpen(); }),
               "the client kept the connection");
    }

    void expectFailure(const char* reason) {
        expect(reaches(State::Stopped), "still starting or playing after the failure");
        if (session.failure().find(reason) == std::string::npos) {
            throw std::runtime_error("the failure is \"" + session.failure() + "\", not \"" + reason + "\"");
        }
    }

    void checkConnectThenPlay(Fixture& server) {
        sigpath::sourceManager.uiTick();
        expect(session.playLocked, "Play is offered while disconnected");
        connect(server);
        sigpath::sourceManager.uiTick();
        expect(session.playLocked && !session.requested(), "Play is offered while connecting, or began by itself");
        auto peer = acceptConnection(server);
        expect(!session.requested(), "connecting began a play");

        for (int pass = 0; pass < 2; ++pass) {
            session.play();
            expect(session.starting(), "Play did not wait for the server");
            acceptPlay(peer);
            expect(pass || !ticksUntil([] { return !session.starting(); }, 200ms), "the play did not wait for the first IQ");
            stream(peer);
            session.stop();
            expect(session.state() == State::Stopped && session.failure().empty(), "Stop did not stop, or left a failure");
            expectStop(peer);
            expect(!session.playLocked, "Stop locked Play on a connected server");
        }

        session.play();
        acceptPlay(peer);
        stream(peer);
        peer.socket->close();
        expectFailure("Disconnected from the SDRIAK server");
        expect(session.playLocked, "Play is offered after the connection was lost");
    }

    // --autostart plays without a connection: the module connects first.
    void checkPlayConnects(Fixture& server) {
        session.play();
        expect(session.starting() && session.failure().empty(), "Play did not wait, or shows the old failure");
        auto peer = serve([&] {
            auto accepted = server.accept();
            greet(accepted);
            return accepted;
        });
        const auto refused = acceptPlay(peer);

        // The server's receiver fails: the play ends, the connection does not.
        peer.sourceError("No such receiver", refused);
        expectFailure("No such receiver");
        serve([&] {
            peer.expectCommand(COMMAND_GET_UI);
            peer.ack(COMMAND_GET_UI);
        });
        expect(!ticksUntil([] { return session.playLocked || session.requested(); }, 100ms),
               "a failed receiver locked Play, or the play began again");

        // Another receiver on the server clears the failure.
        serve([&] {
            peer.command(PACKET_TYPE_COMMAND, COMMAND_UI_INVALIDATED);
            peer.expectCommand(COMMAND_GET_UI);
            peer.sourceMenu(COMMAND_GET_UI, 1);
        });
        expect(ticksUntil([] { return session.failure().empty(); }), "the failure of the previous receiver stayed");

        session.play();
        acceptPlay(peer);
        stream(peer);

        // Connect to another server while playing.
        connect(server);
        expect(session.state() == State::Stopped && session.failure().empty(), "Connect did not stop the play");
        peer = acceptConnection(server);
        session.play();
        acceptPlay(peer);
        stream(peer);
    }

    void checkSourceChange(Fixture& server) {
        connect(server);
        auto peer = acceptConnection(server);
        session.play();
        acceptPlay(peer);
        stream(peer);
        session.stop(); // as the remote browser does
        sigpath::sourceManager.selectSource("Other");
        expectStop(peer);
        sigpath::sourceManager.selectSource("SDRIAK Server");
        expect(!session.playLocked, "Play is locked, though the connection was kept");

        // Leaving while it connects gives the connection up.
        connect(server);
        peer = serve([&] {
            auto accepted = server.accept();
            accepted.expectCommand(COMMAND_HELLO);
            return accepted;
        });
        expect(session.playLocked, "Play is offered while connecting");
        sigpath::sourceManager.selectSource("Other");
        expect(!session.playLocked, "Play stayed locked for the next source");
        sigpath::sourceManager.selectSource("SDRIAK Server");
        expect(session.playLocked, "Play is offered without a connection");
        expectClosed(peer);
    }

    void checkRefused(Fixture& server) {
        session.play();
        serve([&] {
            auto peer = server.accept();
            peer.expectCommand(COMMAND_HELLO);
            const PacketHeader header{PACKET_TYPE_ERROR, sizeof(PacketHeader) + sizeof(uint8_t)};
            const uint8_t error = ERROR_PROTOCOL_MISMATCH;
            peer.send(&header, sizeof header);
            peer.send(&error, sizeof error);
            expectClosed(peer);
        });
        expectFailure("requires protocol");
        expect(session.playLocked, "Play is offered after the server refused");
    }

    void checkDisable(Fixture& server, ModuleManager::Instance& module) {
        connect(server);
        auto peer = acceptConnection(server);
        session.play();
        acceptPlay(peer);
        stream(peer);
        module.disable();
        expect(session.state() == State::Stopped && session.failure().empty(), "disabling the module did not stop the play");
        module.enable();
        expectStop(peer);
        // Left playing for the deletion of the module.
        session.play();
        acceptPlay(peer);
        stream(peer);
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
    test_support::TemporaryDirectory root("sdriak_server_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);

    gui::uiDispatcher().open(); // this is the UI thread

    firstTestPort = 25120;
    Fixture server;
    test_support::writeFile(root.path / "sdriak_server_source_config.json",
        ("{\"hostname\":\"127.0.0.1\",\"port\":" + std::to_string(server.port) + ",\"servers\":{}}").c_str());

    // The module records the servers it connected to.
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
    sigpath::sourceManager.selectSource("SDRIAK Server");
    int failures = report("connect, play, stop and lost connection", [&] { checkConnectThenPlay(server); });
    failures += report("play connects, failed receiver, other server", [&] { checkPlayConnects(server); });
    failures += report("source change", [&] { checkSourceChange(server); });
    failures += report("refused connection", [&] { checkRefused(server); });
    failures += report("disabled module", [&] { checkDisable(server, *module); });
    _DELETE_INSTANCE_(module);
    failures += report("deleted module", [] {
        expect(session.state() == State::Stopped, "still playing from a deleted module");
        expect(!sigpath::remoteRegistry.hasHandler(remote::RemoteKind::SDRIAKServer), "the remote browser still calls the module");
    });
    _END_();
    core::configManager.shutdown();
    sigpath::iqFrontEnd.stop();
    sigpath::sourceManager.unregisterSource("Other");
    gui::uiDispatcher().close();
    return failures ? 1 : 0;
}
