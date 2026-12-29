#include "sdriak_server_session.h"
#include "test_support.h"

#include <imgui/imgui_internal.h>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using namespace server;
    using test_support::expect;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        while (Clock::now() < deadline) {
            if (ready()) { return true; }
            std::this_thread::sleep_for(2ms);
        }
        return ready();
    }

    struct Peer {
        std::shared_ptr<net::Socket> socket;

        void read(void* destination, size_t size) {
            const auto deadline = Clock::now() + 2s;
            auto* data = static_cast<uint8_t*>(destination);
            while (size) {
                const int count = socket->recv(data, size, false, 25);
                expect(socket->isOpen() && Clock::now() < deadline, "expected a command from the client");
                if (count > 0) { data += count; size -= count; }
            }
        }

        void send(const void* source, size_t size) {
            const auto deadline = Clock::now() + 2s;
            auto* data = static_cast<const uint8_t*>(source);
            while (size) {
                const int count = socket->send(data, size);
                expect(socket->isOpen() && Clock::now() < deadline, "could not send the loopback response");
                if (count > 0) { data += count; size -= count; }
                else { std::this_thread::sleep_for(2ms); }
            }
        }

        std::vector<uint8_t> expectCommand(Command expected, PacketType kind = PACKET_TYPE_COMMAND) {
            PacketHeader header;
            read(&header, sizeof header);
            expect(header.type == kind && header.size >= sizeof header + sizeof(CommandHeader)
                   && header.size < 1024, "unexpected packet header");
            CommandHeader command;
            read(&command, sizeof command);
            if (command.cmd != expected) {
                throw std::runtime_error("Expected command " + std::to_string(expected) + ", received " + std::to_string(command.cmd));
            }
            std::vector<uint8_t> payload(header.size - sizeof header - sizeof command);
            read(payload.data(), payload.size());
            return payload;
        }

        void expectTune(double frequency) {
            const auto payload = expectCommand(COMMAND_SET_FREQUENCY);
            expect(payload.size() == sizeof(double), "incorrect tune payload size");
            double actual;
            std::memcpy(&actual, payload.data(), sizeof actual);
            expect(actual == frequency, "the client sent a superseded frequency");
        }

        void expectQuiet() {
            uint8_t data;
            expect(socket->recv(&data, 1, false, 80) == 0 && socket->isOpen(), "unexpected traffic while an ACK was pending");
        }

        void command(PacketType type, Command cmd, const void* payload = nullptr, uint32_t size = 0) {
            const PacketHeader header{static_cast<uint32_t>(type), static_cast<uint32_t>(sizeof(PacketHeader) + sizeof(CommandHeader)) + size};
            const CommandHeader code{static_cast<uint32_t>(cmd)};
            send(&header, sizeof header);
            send(&code, sizeof code);
            send(payload, size);
        }

        // Menu replies carry the controls the tests change, so the session
        // does not drop their queued changes as stale.
        static void pushFixtureControls(SmGui::DrawList& menu) {
            for (const char* id : {"test checkbox", "port", "##held", "##slider", "##press"}) {
                menu.pushStep(SmGui::DRAW_STEP_CHECKBOX, false);
                menu.pushString(id);
                menu.pushBool(false);
            }
        }

        void menuReply(Command cmd, std::optional<int> sourceId = std::nullopt,
                       const char* host = "old.example", int port = 1234) {
            SmGui::DrawList menu;
            pushFixtureControls(menu);
            menu.pushStep(SmGui::DRAW_STEP_INPUT_TEXT, true, true);
            menu.pushString("Startup host");
            menu.pushString(host);
            menu.pushInt(128);
            menu.pushInt(0);
            menu.pushStep(SmGui::DRAW_STEP_INPUT_INT, true, true);
            menu.pushString("Startup port");
            menu.pushInt(port);
            menu.pushInt(0);
            menu.pushInt(0);
            menu.pushInt(0);
            if (sourceId) {
                menu.pushStep(SmGui::DRAW_STEP_COMBO, true);
                menu.pushString(SERVER_SOURCE_SELECTOR_ID);
                menu.pushInt(*sourceId);
                menu.pushString(SmGui::ImStrToString("First\0Second\0"));
                menu.pushInt(-1);
            }
            std::vector<uint8_t> payload(menu.getSize());
            const auto size = static_cast<int>(payload.size());
            expect(menu.store(payload.data(), size) == size, "could not encode the fixture menu");
            command(PACKET_TYPE_COMMAND_ACK, cmd, payload.data(), static_cast<uint32_t>(payload.size()));
        }

        void ack(Command cmd) {
            if (cmd == COMMAND_GET_UI || cmd == COMMAND_UI_ACTION) { menuReply(cmd, 0); }
            else { command(PACKET_TYPE_COMMAND_ACK, cmd); }
        }

        void sourceMenu(Command cmd, int sourceId) { menuReply(cmd, sourceId); }

        void typedMenuReply(Command cmd, const char* rejection = "", const char* host = "old.example", int port = 1234,
                            const char* endpoint = nullptr, bool canConnect = true) {
            SmGui::DrawList menu;
            menu.pushStep(SmGui::DRAW_STEP_COMBO, true);
            menu.pushString(SERVER_SOURCE_SELECTOR_ID);
            menu.pushInt(0);
            menu.pushString(SmGui::ImStrToString("Network receiver\0"));
            menu.pushInt(-1);
            const std::string prefix = endpoint ? endpoint : "rtltcp";
            const std::string hostId = prefix + ".host";
            const std::string portId = prefix + ".port";
            // Deliberately show the dependent setting first.
            SmGui::startRecord(&menu);
            if (!endpoint) {
                SmGui::RecordStartupControl({"rtltcp.raw_iq", "Raw IQ", false, 0, 0, {hostId, portId}});
            }
            SmGui::RecordStartupControl({hostId, "Host", std::string(host), 0, 1023, {}});
            SmGui::RecordStartupControl({portId, "Port", port, 1, 65535, {}});
            if (endpoint && canConnect) {
                SmGui::RecordStartupAction((prefix + ".connect").c_str(), "Connect", {hostId, portId});
            }
            SmGui::stopRecord();
            SmGui::DrawListElem result{};
            result.type = SmGui::DRAW_LIST_ELEM_TYPE_STRING;
            result.str = rejection;
            const int offset = cmd == COMMAND_SET_STARTUP_CONTROL || cmd == COMMAND_RUN_STARTUP_ACTION
                ? SmGui::DrawList::getItemSize(result) : 0;
            std::vector<uint8_t> payload(offset + menu.getSize());
            if (offset) {
                expect(SmGui::DrawList::storeItem(result, payload.data(), offset) == offset, "could not encode the edit result");
            }
            expect(menu.store(payload.data() + offset, static_cast<int>(payload.size()) - offset) == menu.getSize(),
                   "could not encode the typed menu");
            command(PACKET_TYPE_COMMAND_ACK, cmd, payload.data(), static_cast<uint32_t>(payload.size()));
        }

        void greet(bool sendRate = true, uint32_t capabilities = 0, bool typed = false, const char* endpoint = nullptr) {
            const auto payload = expectCommand(COMMAND_HELLO);
            expect(payload.size() == sizeof(HelloPayload), "incorrect hello size");
            HelloPayload client{};
            std::memcpy(&client, payload.data(), sizeof client);
            expect((client.capabilities & capabilities) == capabilities, "the client did not advertise the test capability");
            const auto hello = makeHelloPayload(capabilities);
            command(PACKET_TYPE_COMMAND_ACK, COMMAND_HELLO, &hello, sizeof hello);
            const double rate = 48000.0;
            if (sendRate) { pushRate(rate); }
            expectCommand(COMMAND_GET_UI);
            if (typed) { typedMenuReply(COMMAND_GET_UI, "", endpoint ? "" : "old.example", 1234, endpoint); }
            else { ack(COMMAND_GET_UI); }
        }

        void pushRate(double rate) {
            command(PACKET_TYPE_COMMAND, COMMAND_SET_SAMPLERATE, &rate, sizeof rate);
        }

        void pushLimits(bool enabled, double low, double high) {
            std::array<uint8_t, 1 + 2 * sizeof(double)> payload{};
            payload[0] = enabled;
            std::memcpy(payload.data() + 1, &low, sizeof low);
            std::memcpy(payload.data() + 1 + sizeof low, &high, sizeof high);
            command(PACKET_TYPE_COMMAND, COMMAND_SET_TUNING_LIMITS, payload.data(), payload.size());
        }

        void receiverBarrier() {
            const uint32_t counter = 1;
            command(PACKET_TYPE_COMMAND, COMMAND_HEARTBEAT, &counter, sizeof counter);
            const auto echo = expectCommand(COMMAND_HEARTBEAT, PACKET_TYPE_COMMAND_ACK);
            expect(echo.size() == sizeof counter && std::memcmp(echo.data(), &counter, sizeof counter) == 0,
                   "the receiver did not reach the barrier");
        }

        void sendIq(float sample = 0.0f) {
            constexpr int count = 64;
            std::array<uint8_t, 8 + count * sizeof(dsp::complex_t)> bytes{};
            const uint16_t pcm = dsp::compression::PCM_TYPE_F32;
            std::memcpy(bytes.data() + 2, &pcm, sizeof pcm);
            for (int i = 0; i < count; ++i) {
                std::memcpy(bytes.data() + 8 + i * sizeof(dsp::complex_t), &sample, sizeof sample);
            }
            const PacketHeader header{PACKET_TYPE_BASEBAND, sizeof(PacketHeader) + bytes.size()};
            send(&header, sizeof header);
            send(bytes.data(), bytes.size());
        }

        void sourceError(std::string reason, uint64_t playbackId = 0) {
            const auto idSize = playbackId ? sizeof(playbackId) : 0;
            const PacketHeader header{PACKET_TYPE_ERROR, static_cast<uint32_t>(sizeof(PacketHeader) + 1 + idSize + reason.size())};
            const uint8_t error = ERROR_UPSTREAM_SOURCE_FAILED;
            send(&header, sizeof header);
            send(&error, sizeof error);
            send(&playbackId, idSize);
            send(reason.data(), reason.size());
        }
    };

    // Each program that ctest runs at the same time has its own 20 ports.
    uint16_t firstTestPort = 25030;

    struct Fixture {
        uint16_t port = firstTestPort;
        std::shared_ptr<net::Listener> listener;

        Fixture() {
            for (; port < firstTestPort + 20; ++port) {
                try { listener = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve a loopback port");
        }

        Peer accept() {
            auto socket = listener->accept(nullptr, 4000);
            expect(bool(socket), "the session did not reach the fixture");
            return {std::move(socket)};
        }
    };

    struct Owner {
        std::shared_ptr<Session> session;
        ~Owner() { if (session) { session->retire(); } }
    };

    void testConnectionDiagnostics() {
        const auto expectFailure = [](auto reply, const std::string& expected) {
            Fixture fixture;
            auto output = std::make_shared<Session::Stream>(8192);
            Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
            auto peer = fixture.accept();
            peer.expectCommand(COMMAND_HELLO);
            reply(peer);
            expect(waitFor([&] { return owner.session->error() != nullptr; }), "the connection failure was not reported");
            const auto& error = *owner.session->error();
            expect(error.find(expected) != std::string::npos && error.find("matching SDRIAK builds") != std::string::npos,
                   "the connection error lacked the expected diagnosis or upgrade instructions");
        };

        expectFailure([](Peer& peer) {
            const PacketHeader header{PACKET_TYPE_ERROR, sizeof(PacketHeader) + sizeof(uint8_t)};
            const uint8_t error = ERROR_PROTOCOL_MISMATCH;
            peer.send(&header, sizeof header);
            peer.send(&error, sizeof error);
        }, "This client requires protocol " + std::to_string(SERVER_PROTOCOL_MAJOR));

        auto differentHello = makeHelloPayload(0);
        ++differentHello.protocolMajor;
        differentHello.protocolMinor = 7;
        expectFailure([&](Peer& peer) {
            peer.command(PACKET_TYPE_COMMAND_ACK, COMMAND_HELLO, &differentHello, sizeof differentHello);
        }, "The server reports protocol " + std::to_string(differentHello.protocolMajor) + ".7");

        expectFailure([](Peer& peer) {
            const auto hello = makeHelloPayload(0);
            peer.command(PACKET_TYPE_COMMAND_ACK, COMMAND_HELLO, &hello, sizeof hello);
            peer.expectCommand(COMMAND_GET_UI);
            peer.command(PACKET_TYPE_COMMAND_ACK, COMMAND_GET_UI);
        }, "The server sent a source menu this client could not read");
    }

    Client::RemoteState waitForRate(Client& client, double rate) {
        Client::RemoteState state;
        expect(waitFor([&] {
            client.pollRemoteState(state);
            return state.sampleRate == rate;
        }), "the sample-rate update did not reach the owner");
        return state;
    }

    void testPlayback() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet(true, SERVER_PROTOCOL_CAP_SOURCE_ERROR | SERVER_PROTOCOL_CAP_MENU_INVALIDATION);
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "the handshake was not published");
        auto& client = *session.client();
        client.acknowledgeSampleRate(waitForRate(client, 48000.0).rateRevision);
        session.setOptions({dsp::compression::PCM_TYPE_F32, false, 0});
        peer.expectCommand(COMMAND_SET_SAMPLE_TYPE);
        peer.expectCommand(COMMAND_SET_COMPRESSION);

        const uint64_t first = session.play(7100000.0);
        peer.expectTune(7100000.0);
        session.tune(7110000.0);
        session.tune(7120000.0);
        session.tune(7130000.0);
        peer.expectQuiet();
        expect(!session.receivedFirstIq(first), "playback completed without an ACK or IQ");
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectTune(7130000.0);
        peer.expectQuiet();
        expect(!session.receivedFirstIq(first), "the previous tune admitted playback");
        peer.ack(COMMAND_SET_FREQUENCY);
        expect(peer.expectCommand(COMMAND_START).empty(), "an older server received a tagged START");
        peer.expectCommand(COMMAND_GET_UI);
        // The upstream source may still be negotiating at the old six-second cutoff.
        std::this_thread::sleep_for(6200ms);
        expect(!session.error() && !session.receivedFirstIq(first), "slow upstream startup disconnected the client");
        peer.sendIq();
        expect(waitFor([&] { return session.receivedFirstIq(first); }), "the first IQ block did not admit Play");
        expect(output->read_for(1s) == 64, "IQ did not reach the source stream");
        output->flush();

        // Hold both frequency and menu ACKs. STOP must still be transmitted.
        session.tune(7140000.0);
        peer.expectTune(7140000.0);
        const auto begin = Clock::now();
        session.stop();
        expect(Clock::now() - begin < 100ms, "Stop waited for a reply");
        peer.expectCommand(COMMAND_STOP);
        const auto cancelled = session.play(7200000.0);
        peer.expectQuiet();
        session.stop();
        const auto newest = session.play(7300000.0);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectTune(7300000.0);
        peer.expectQuiet();
        expect(!session.receivedFirstIq(cancelled) && !session.receivedFirstIq(newest), "an old ACK admitted a replacement");
        peer.ack(COMMAND_GET_UI);
        peer.expectCommand(COMMAND_GET_UI); // The Stop refresh was queued behind the first one.
        peer.ack(COMMAND_GET_UI);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectCommand(COMMAND_START);
        peer.expectCommand(COMMAND_GET_UI);
        peer.sendIq();
        expect(waitFor([&] { return session.receivedFirstIq(newest); }), "replacement playback did not consume its own IQ");

        peer.ack(COMMAND_GET_UI);
        Client::MenuAction action{};
        action.id = "test checkbox";
        action.value.type = SmGui::DRAW_LIST_ELEM_TYPE_BOOL;
        action.value.b = true;
        action.syncRequired = true;
        expect(session.queueMenuAction(std::move(action)), "the session rejected a remote menu action");
        const auto menu = peer.expectCommand(COMMAND_UI_ACTION);
        expect(!menu.empty() && menu.front() == 1 && session.remoteMenuBusy(), "the menu action did not request resync");
        Client::MenuAction endpoint{};
        endpoint.id = "port";
        endpoint.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        endpoint.value.i = 1234;
        endpoint.syncRequired = true;
        expect(session.queueMenuAction(std::move(endpoint)), "an in-flight resync rejected the committed port");
        peer.command(PACKET_TYPE_COMMAND, COMMAND_UI_INVALIDATED);
        session.tune(7400000.0);
        peer.expectTune(7400000.0);
        peer.ack(COMMAND_UI_ACTION);
        peer.expectCommand(COMMAND_UI_ACTION);
        expect(session.remoteMenuBusy(), "the first ACK cleared the second edit's resync");
        peer.ack(COMMAND_UI_ACTION);
        peer.expectCommand(COMMAND_GET_UI);
        peer.ack(COMMAND_GET_UI);
        expect(waitFor([&] { return !session.remoteMenuBusy(); }), "the menu ACK did not complete resync");
        peer.sourceError("RTL-TCP did not send IQ samples");
        expect(waitFor([&] { return session.error() != nullptr; }) &&
               session.error()->find("RTL-TCP did not send IQ samples") != std::string::npos,
               "the upstream failure was replaced with a disconnect error");
        session.retire();
        Owner replacement{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto next = fixture.accept();
        next.greet();
        expect(waitFor([&] { return replacement.session->client() != nullptr; }), "retirement blocked the new connection");
        auto lifetime = std::weak_ptr<Session>(replacement.session);
        replacement.session->retire();
        replacement.session.reset();
        expect(waitFor([&] { return lifetime.expired(); }), "the retired session retained its client");
    }

    void testRecoverableSourceFailure() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet(true, SERVER_PROTOCOL_CAP_SOURCE_ERROR | SERVER_PROTOCOL_CAP_MENU_INVALIDATION |
                         SERVER_PROTOCOL_CAP_RECOVERABLE_SOURCE_ERROR);
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "the handshake was not published");
        auto* const client = session.client();
        client->acknowledgeSampleRate(waitForRate(*client, 48000.0).rateRevision);
        session.setOptions({dsp::compression::PCM_TYPE_F32, false, 0});
        peer.expectCommand(COMMAND_SET_SAMPLE_TYPE);
        peer.expectCommand(COMMAND_SET_COMPRESSION);

        peer.command(PACKET_TYPE_COMMAND, COMMAND_UI_INVALIDATED);
        peer.expectCommand(COMMAND_GET_UI);
        peer.sourceMenu(COMMAND_GET_UI, 0);
        expect(waitFor([&] { return client->remoteSourceId() == 0; }), "the initial source was not applied");

        const auto start = [&](double frequency, int sourceId) {
            const auto run = session.play(frequency);
            peer.expectTune(frequency);
            peer.ack(COMMAND_SET_FREQUENCY);
            const auto payload = peer.expectCommand(COMMAND_START);
            expect(payload.size() == sizeof(run) && std::memcmp(payload.data(), &run, sizeof(run)) == 0,
                   "START did not carry its playback ID");
            peer.expectCommand(COMMAND_GET_UI);
            peer.sourceMenu(COMMAND_GET_UI, sourceId);
            return run;
        };
        const auto first = start(7100000.0, 0);
        peer.sourceError("Upstream timed out", first);
        peer.sendIq();
        peer.expectCommand(COMMAND_GET_UI);
        peer.sourceMenu(COMMAND_GET_UI, 0);
        Session::PlaybackFailure failure;
        expect(waitFor([&] { return session.takePlaybackFailure(failure); }) &&
               failure.playbackId == first && failure.sourceId == 0 &&
               failure.reason.find("Upstream timed out") != std::string::npos,
               "the failed startup did not reach the playback owner");
        expect(!session.error() && session.client() == client && client->isOpen(),
               "a recoverable failure ended the connection");
        expect(!session.receivedFirstIq(first) && output->read_for(80ms) == 0,
               "IQ after the error admitted the failed run");

        Client::MenuAction action{};
        action.id = SERVER_SOURCE_SELECTOR_ID;
        action.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        action.value.i = 1;
        action.syncRequired = true;
        expect(session.queueMenuAction(std::move(action)), "the remote menu was locked after failure");
        peer.expectCommand(COMMAND_UI_ACTION);
        peer.sourceMenu(COMMAND_UI_ACTION, 1);
        expect(waitFor([&] { return client->remoteSourceId() == 1; }), "the remote source could not change after failure");

        const auto retry = start(7200000.0, 1);
        peer.sourceError("Late error from the first run", first);
        peer.sendIq();
        expect(waitFor([&] { return session.receivedFirstIq(retry); }) && !session.takePlaybackFailure(failure),
               "an earlier failure affected the retry");
        expect(output->read_for(1s) == 64, "retry IQ did not reach the source stream");
        output->flush();

        peer.sourceError("Upstream disconnected", retry);
        peer.expectCommand(COMMAND_GET_UI);
        peer.sourceMenu(COMMAND_GET_UI, 1);
        expect(waitFor([&] { return session.takePlaybackFailure(failure); }) &&
               failure.playbackId == retry && failure.sourceId == 1 && client->isOpen() && !session.error(),
               "an upstream failure during playback ended the connection or lost the diagnostic");
        peer.receiverBarrier();
    }

    void testSampleRateBoundary() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "no client for the sample-rate boundary test");
        auto& client = *session.client();
        const auto initial = waitForRate(client, 48000.0);
        client.acknowledgeSampleRate(initial.rateRevision);
        session.setOptions({dsp::compression::PCM_TYPE_F32, false, 0});
        peer.expectCommand(COMMAND_SET_SAMPLE_TYPE);
        peer.expectCommand(COMMAND_SET_COMPRESSION);

        const auto run = session.play(7100000.0);
        peer.expectTune(7100000.0);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectCommand(COMMAND_START);
        peer.expectCommand(COMMAND_GET_UI);
        peer.ack(COMMAND_GET_UI);
        peer.sendIq(0.125f);
        expect(output->read_for(1s) == 64 && output->readBuf[0].re == 0.125f, "initial-rate IQ did not arrive");
        output->flush();
        expect(waitFor([&] { return session.receivedFirstIq(run); }), "initial-rate IQ did not confirm Play");

        peer.pushRate(96000.0);
        peer.sendIq(0.75f);
        const auto changed = waitForRate(client, 96000.0);
        client.acknowledgeSampleRate(initial.rateRevision);
        expect(output->read_for(80ms) == 0, "new-rate IQ passed before the owner applied its rate");
        client.acknowledgeSampleRate(changed.rateRevision);
        expect(output->read_for(1s) == 64 && output->readBuf[0].re == 0.75f, "the first new-rate block was not held");
        output->flush();

        peer.pushRate(192000.0);
        peer.sendIq(0.5f);
        waitForRate(client, 192000.0);
        session.stop();
        peer.expectCommand(COMMAND_STOP);
        peer.expectCommand(COMMAND_GET_UI);
        peer.ack(COMMAND_GET_UI);
        peer.receiverBarrier();
        expect(output->read_for(80ms) == 0 && !session.error(), "Stop did not discard IQ held for a rate change");
    }

    void testRemoteState() {
        auto output = std::make_shared<Session::Stream>(8192);
        Fixture fixture;
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        expect(waitFor([&] { return owner.session->client() != nullptr; }), "no client for testing pushed state");
        auto& client = *owner.session->client();

        Client::RemoteState snapshot;
        expect(client.pollRemoteState(snapshot) == Client::StateRead::Updated && snapshot.sampleRate == 48000.0 &&
               !snapshot.limits, "the negotiated state was not available on admission");
        peer.pushLimits(true, 100000, 50000000);
        peer.pushRate(96000.0);
        peer.pushLimits(true, 5000000, 15000000);
        peer.pushRate(192000.0);
        peer.receiverBarrier();
        expect(client.pollRemoteState(snapshot) == Client::StateRead::Updated && snapshot.sampleRate == 192000.0 &&
               snapshot.limits && snapshot.limits->minimum == 5000000 && snapshot.limits->maximum == 15000000,
               "independent wire fields did not coalesce into a complete latest snapshot");
        expect(client.pollRemoteState(snapshot) == Client::StateRead::Empty, "an old snapshot was applied twice");

        peer.pushLimits(false, 0, 0);
        peer.pushRate(192000.0);
        peer.receiverBarrier();
        expect(client.pollRemoteState(snapshot) == Client::StateRead::Updated && snapshot.sampleRate == 192000.0 &&
               !snapshot.limits, "clearing the limits lost the negotiated rate");

        owner.session->retire();
        Owner replacement{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto next = fixture.accept();
        next.greet(false);
        expect(waitFor([&] { return replacement.session->client() != nullptr; }), "the replacement did not connect");
        Client::RemoteState fresh;
        expect(replacement.session->client()->pollRemoteState(fresh) == Client::StateRead::Empty &&
               fresh.sampleRate == 1000000.0 && !fresh.limits, "the replacement inherited the previous remote state");
    }

    // An overdue reply on a live link is still awaited. The late reply
    // answers its own request, and the connection stays usable.
    void testMissingTuneAck() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "the handshake was not published");
        auto& client = *session.client();
        client.acknowledgeSampleRate(waitForRate(client, 48000.0).rateRevision);

        const uint64_t run = session.play(7100000.0);
        peer.expectTune(7100000.0);
        session.tune(7110000.0);
        expect(waitFor([&] { return !session.serverResponding(); }, 12s), "an overdue frequency ACK was not reported");
        expect(!session.error() && session.client() && session.client()->isOpen(),
               "an overdue frequency ACK closed a live connection");
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectTune(7110000.0);
        expect(waitFor([&] { return session.serverResponding(); }), "a late ACK did not clear the overdue state");
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectCommand(COMMAND_START);
        peer.expectCommand(COMMAND_GET_UI);
        peer.sendIq();
        expect(waitFor([&] { return session.receivedFirstIq(run); }), "playback did not start after the late ACK");
    }

    // Missing IQ after START fails that Play and keeps the connection.
    void testFirstIqTimeoutKeepsConnection() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output, 300ms)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "the handshake was not published");
        auto& client = *session.client();
        client.acknowledgeSampleRate(waitForRate(client, 48000.0).rateRevision);

        const uint64_t run = session.play(7100000.0);
        peer.expectTune(7100000.0);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectCommand(COMMAND_START);
        peer.expectCommand(COMMAND_GET_UI);
        peer.expectCommand(COMMAND_STOP);
        Session::PlaybackFailure failure;
        expect(waitFor([&] { return session.takePlaybackFailure(failure); }) && failure.playbackId == run &&
               failure.reason.find("did not send IQ") != std::string::npos,
               "missing IQ did not fail the Play request");
        expect(!session.error() && session.client() && session.client()->isOpen(),
               "missing IQ closed the connection");
        expect(!session.receivedFirstIq(run), "a failed run was reported as started");
    }

    // A source selection still queued behind a menu reply must reach the
    // server before START, and a tune acknowledged before it is repeated.
    void testMenuActionPrecedesStart() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "the handshake was not published");

        const auto action = [](const char* id, int value) {
            Client::MenuAction result{};
            result.id = id;
            result.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
            result.value.i = value;
            result.syncRequired = true;
            return result;
        };
        expect(session.queueMenuAction(action("##held", 1)), "the first menu action was rejected");
        peer.expectCommand(COMMAND_UI_ACTION);
        expect(session.queueMenuAction(action(SERVER_SOURCE_SELECTOR_ID, 1)), "the source selection was rejected");

        const auto run = session.play(7100000.0);
        expect(!session.queueMenuAction(action(SERVER_SOURCE_SELECTOR_ID, 0)),
               "the source selector accepted a change during startup");
        peer.expectTune(7100000.0);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectQuiet();

        peer.ack(COMMAND_UI_ACTION);
        const auto selection = peer.expectCommand(COMMAND_UI_ACTION);
        const std::string id = SERVER_SOURCE_SELECTOR_ID;
        expect(std::search(selection.begin(), selection.end(), id.begin(), id.end()) != selection.end(),
               "the queued source selection was not sent next");
        peer.expectTune(7100000.0);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectQuiet();
        expect(!session.receivedFirstIq(run), "playback started before the source selection completed");

        peer.ack(COMMAND_UI_ACTION);
        peer.expectCommand(COMMAND_START);
        peer.expectCommand(COMMAND_GET_UI);
        expect(!session.queueMenuAction(action(SERVER_SOURCE_SELECTOR_ID, 0)),
               "the source selector accepted a change after START");

        session.stop();
        expect(session.queueMenuAction(action(SERVER_SOURCE_SELECTOR_ID, 0)), "Stop did not unlock the source selector");
        peer.expectCommand(COMMAND_STOP);
        peer.ack(COMMAND_GET_UI);
        peer.expectCommand(COMMAND_UI_ACTION);
    }

    // Changes made while a resync is pending wait in order. Consecutive
    // changes to one control merge, presses never do, and a change whose
    // control left the newer menu is dropped and reported.
    void testMenuQueueCoalescing() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "the handshake was not published");

        const auto action = [](const char* id, int value, bool sync, bool event = false) {
            Client::MenuAction result{};
            result.id = id;
            result.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
            result.value.i = value;
            result.syncRequired = sync;
            result.event = event;
            return result;
        };
        const auto sent = [&] {
            const auto payload = peer.expectCommand(COMMAND_UI_ACTION);
            SmGui::DrawListElem id, value;
            const int size = static_cast<int>(payload.size());
            const int idSize = SmGui::DrawList::loadItem(id, const_cast<uint8_t*>(payload.data()) + 1, size - 1);
            expect(idSize > 0 && SmGui::DrawList::loadItem(value, const_cast<uint8_t*>(payload.data()) + 1 + idSize,
                                                           size - 1 - idSize) > 0, "could not decode a menu action");
            return std::make_pair(id.str, value.i);
        };

        expect(session.queueMenuAction(action("##held", 1, true)), "the first change was rejected");
        expect(sent().first == "##held", "the first change was not sent");
        expect(session.queueMenuAction(action("##slider", 1, false)) &&
               session.queueMenuAction(action("##slider", 2, false)) &&
               session.queueMenuAction(action("##slider", 3, false)),
               "a change was refused while a resync was pending");
        expect(session.queueMenuAction(action("##press", 0, false, true)) &&
               session.queueMenuAction(action("##press", 0, false, true)), "a press was refused");
        expect(session.queueMenuAction(action("##gone", 1, true)), "a change to a control was refused");
        peer.expectQuiet();
        expect(session.remoteMenuBusy(), "queued changes were sent before the pending reply");

        peer.ack(COMMAND_UI_ACTION);
        const auto slider = sent();
        expect(slider.first == "##slider" && slider.second == 3, "consecutive changes did not merge into the latest value");
        expect(sent().first == "##press" && sent().first == "##press", "two presses were merged");
        peer.expectQuiet();
        std::string dropped;
        expect(waitFor([&] { return session.takeDroppedMenuAction(dropped); }) && dropped == "##gone",
               "a change to a control missing from the new menu was not reported");
        expect(waitFor([&] { return !session.remoteMenuBusy(); }), "a dropped resync kept the menu busy");
    }

    // The server must not apply a change to a widget it draws disabled.
    void testDisabledWidgetIgnoresDiff() {
        SmGui::init(true);
        SmGui::DrawListElem value{};
        value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        value.i = 2;
        SmGui::setDiff("##sel", value);
        int selected = 0;
        SmGui::BeginDisabled();
        const bool disabledChanged = SmGui::Combo("##sel", &selected, "a\0b\0c\0");
        SmGui::EndDisabled();
        expect(!disabledChanged && selected == 0, "a disabled widget applied a stale remote change");
        expect(SmGui::Combo("##sel", &selected, "a\0b\0c\0") && selected == 2, "an enabled widget ignored its change");
        SmGui::setDiff("", {});
        SmGui::init(false);
    }

    // A change dropped for a disabled widget is reported once.
    void testDisabledDiffIsReported() {
        SmGui::init(true);
        SmGui::DrawListElem value{};
        value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        value.i = 2;
        SmGui::setDiff("##sel", value);
        int selected = 0;
        SmGui::BeginDisabled();
        SmGui::Combo("##sel", &selected, "a b c ");
        SmGui::EndDisabled();
        expect(SmGui::takeDiffRejected() && !SmGui::takeDiffRejected(), "a dropped change was not reported once");
        SmGui::setDiff("##sel", value);
        SmGui::Combo("##sel", &selected, "a b c ");
        expect(!SmGui::takeDiffRejected(), "an applied change was reported as dropped");
        SmGui::setDiff("", {});
        SmGui::init(false);
    }

    void testRemoteInputFlagsAreReserved() {
        SmGui::DrawList recorded;
        SmGui::init(true);
        SmGui::startRecord(&recorded);
        char host[128] = {};
        int port = 1234;
        float gain = 1.25f;
        double rate = 2.5;
        SmGui::InputText("Host", host, sizeof host, ImGuiInputTextFlags_ReadOnly);
        const auto textSlot = recorded.elements.size() - 1;
        SmGui::InputInt("Port", &port, 0, 0, ImGuiInputTextFlags_ReadOnly);
        const auto intSlot = recorded.elements.size() - 1;
        SmGui::InputFloat("Gain", &gain, 0.0f, 0.0f, "%.2f", ImGuiInputTextFlags_ReadOnly);
        const auto floatSlot = recorded.elements.size() - 1;
        SmGui::InputDouble("Rate", &rate, 0.0, 0.0, "%.2f", ImGuiInputTextFlags_ReadOnly);
        const auto doubleSlot = recorded.elements.size() - 1;
        SmGui::stopRecord();
        SmGui::init(false);

        const auto roundTrip = [&] {
            const int size = recorded.getSize();
            std::vector<uint8_t> bytes(size);
            expect(recorded.store(bytes.data(), size) == size, "could not encode the remote input controls");
            SmGui::DrawList menu;
            expect(menu.load(bytes.data(), size) == size, "could not decode the remote input controls");
            return menu;
        };
        auto menu = roundTrip();
        for (const auto slot : {textSlot, intSlot, floatSlot, doubleSlot}) {
            expect(menu.elements[slot].type == SmGui::DRAW_LIST_ELEM_TYPE_INT && menu.elements[slot].i == 0,
                   "the recorded input flag slot was not zero");
            recorded.elements[slot].i = ImGuiInputTextFlags_ReadOnly;
        }
        recorded.elements[textSlot].i |= ImGuiInputTextFlags_EnterReturnsTrue;
        menu = roundTrip();

        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        io.Fonts->Build();

        Client::MenuAction action{};
        const auto frame = [&](std::optional<int> focus = {}, bool waitingForSync = false) {
            action = {};
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({400, 180});
            ImGui::Begin("Reserved input flags");
            if (focus) { ImGui::SetKeyboardFocusHere(*focus); }
            menu.draw(action.id, action.value, action.syncRequired, waitingForSync);
            ImGui::End();
            ImGui::Render();
        };

        frame(0, true);
        frame({}, true);
        expect(!ImGui::IsAnyItemActive(), "an incoming flag enabled the text field during synchronization");

        const auto edit = [&](int field, const char* text) {
            frame(field);
            frame();
            io.AddInputCharactersUTF8(text);
            frame();
        };
        edit(0, "loopback.example");
        expect(action.id == "Host" && action.value.str == "loopback.example", "remote text input used the reserved flags");
        edit(1, "2345");
        expect(action.id == "Port" && action.value.i == 2345, "remote integer input used the reserved flags");
        edit(2, "3.5");
        expect(action.id == "Gain" && action.value.f == 3.5f, "remote float input used the reserved flags");
        edit(3, "4.25");
        expect(action.id == "Rate" && action.value.d == 4.25, "remote double input used the reserved flags");
    }

    void testStartupDraftWhileFocused(int step) {
        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        io.Fonts->Build();
        SmGui::init(false);

        SmGui::DrawList original;
        original.pushStep(SmGui::DRAW_STEP_INPUT_TEXT, true, true);
        original.pushString("Host");
        original.pushString("");
        original.pushInt(128);
        original.pushInt(0);
        SmGui::StartupEdits serverEdits;
        int port = 1234;
        SmGui::init(true);
        SmGui::startRecord(&original, step != 0);
        SmGui::InputIntOnPlay("Port", &port, step, 10 * step, serverEdits, SmGui::StartupIntRange{1, 5000});
        SmGui::stopRecord();
        SmGui::init(false);
        expect(original.elements[5].step == (step ? SmGui::DRAW_STEP_BOUNDED_STARTUP_INT : SmGui::DRAW_STEP_INPUT_INT),
               "the recorded startup integer did not match the peer's range support");
        original.pushStep(SmGui::DRAW_STEP_CHECKBOX, true, true);
        original.pushString("Raw IQ");
        original.pushBool(false);
        const int size = original.getSize();
        std::vector<uint8_t> bytes(size);
        expect(original.store(bytes.data(), size) == size, "could not encode the startup fields");
        SmGui::DrawList menu;
        expect(menu.load(bytes.data(), size) == size, "could not decode the startup fields");

        SmGui::StartupEdits drafts;
        ImVec2 rawIqCenter;
        const auto frame = [&](std::optional<int> focus = {}, bool locked = false) {
            std::string id;
            SmGui::DrawListElem value{};
            bool sync = false;
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({400, 340});
            ImGui::Begin("Startup settings");
            if (locked) { ImGui::ClearActiveID(); }
            if (focus) { ImGui::SetKeyboardFocusHere(*focus); }
            menu.draw(id, value, sync, true, nullptr, nullptr, drafts, locked);
            const auto min = ImGui::GetItemRectMin();
            const auto max = ImGui::GetItemRectMax();
            rawIqCenter = {(min.x + max.x) / 2, (min.y + max.y) / 2};
            ImGui::End();
            ImGui::Render();
            expect(id.empty(), "editing a startup field sent an immediate action");
        };

        frame(0);
        frame();
        io.AddInputCharactersUTF8("new.example");
        frame();
        frame(1);
        frame();
        io.AddInputCharactersUTF8("-23.4+5*/abc");
        frame();
        expect(ImGui::IsAnyItemActive(), "the port field lost focus before Play");

        std::vector<SmGui::StartupChange> changes;
        expect(drafts.collect(menu, changes).empty() && changes.size() == 2,
               "Play did not collect both startup drafts");
        expect(changes[0].id == "Host" && changes[0].value.str == "new.example" &&
               changes[1].id == "Port" && changes[1].value.i == 2345,
               "Play did not collect the startup values in menu order with digits only in the numeric field");

        expect(drafts.collect(menu, changes, true).empty() && changes.size() == 1 && changes[0].id == "Host",
               "focus loss did not make just the host ready to send");
        drafts.markSubmitted("Host");
        expect(drafts.collect(menu, changes, true).empty() && changes.empty(),
               "the host was ready to resend while its reply was pending");
        menu.elements[2].str = "new.example";

        io.AddKeyEvent(ImGuiKey_Escape, true);
        frame();
        expect(drafts.collect(menu, changes).empty() && changes.empty(),
               "Escape submitted the reverted port or replayed the acknowledged host");
        io.AddKeyEvent(ImGuiKey_Escape, false);
        frame();

        frame(0);
        frame();
        io.AddInputCharactersUTF8(".extra");
        frame();
        io.AddKeyEvent(ImGuiKey_Escape, true);
        frame();
        expect(drafts.collect(menu, changes).empty() && changes.empty(),
               "Escape submitted the reverted host");
        io.AddKeyEvent(ImGuiKey_Escape, false);
        frame();

        frame(1);
        frame();
        io.AddInputCharactersUTF8("3456");
        frame();
        frame(0);
        frame();
        expect(drafts.collect(menu, changes, true).empty() && changes.size() == 1 &&
               changes[0].id == "Port" && changes[0].value.i == 3456,
               "focus loss did not make the changed whole number ready to send");

        drafts.markSubmitted();
        frame(1);
        frame();
        io.AddInputCharactersUTF8("4567");
        frame();
        frame({}, true);
        expect(drafts.collect(menu, changes, true).empty() && changes.empty(),
               "locking the startup menu made the focused field ready to resend");
        expect(drafts.collect(menu, changes).empty() && changes.size() == 1 && changes[0].value.i == 4567,
               "locking the startup menu lost the last value for Play");

        drafts.clear();
        frame(0);
        frame();
        io.AddInputCharactersUTF8(" invalid");
        frame();
        frame(1);
        frame();
        expect(drafts.collect(menu, changes, true).empty() && changes.size() == 1 && changes[0].id == "Host",
               "the edited host was not ready");
        drafts.markSubmitted("Host");
        drafts.markRejected(changes[0].id, changes[0].value);

        io.AddInputCharactersUTF8("2345");
        frame();
        io.AddMousePosEvent(rawIqCenter.x, rawIqCenter.y);
        frame();
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        frame();
        expect(drafts.checked("Raw IQ", false), "could not toggle Raw IQ");
        expect(drafts.collect(menu, changes, true).empty() && changes.size() == 1 && changes[0].id == "Port",
               "the rejected host blocked an independent port edit");
        drafts.markSubmitted("Port");
        menu.elements.back().b = true;
        expect(drafts.collect(menu, changes, true).empty() && changes.empty() && drafts.has("Raw IQ"),
               "Raw IQ was applied or discarded before the endpoint was accepted");
        expect(drafts.collect(menu, changes).empty() && changes.size() == 3 && changes.back().id == "Raw IQ",
               "Play did not preserve the pending endpoint and Raw IQ ordering");

        if (step) {
            frame(1);
            frame();
            io.AddInputCharactersUTF8("6000");
            frame();
            frame(0);
            frame();
            expect(drafts.collect(menu, changes, true).empty() && changes.empty(),
                   "focus loss submitted a typed value outside the startup range");
            const auto error = drafts.collect(menu, changes);
            expect(error.find("between 1 and 5000") != std::string::npos && error.find("Port") != std::string::npos,
                   "Play did not identify the invalid field and its range");
        }
    }

    void testStartupIntButtonsStayInRange() {
        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        io.Fonts->Build();
        SmGui::init(false);

        SmGui::StartupEdits drafts;
        ImVec2 increase;
        ImVec2 decrease;
        int current = 1900;
        const auto frame = [&] {
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({400, 160});
            ImGui::Begin("Startup rate");
            const auto position = ImGui::GetCursorScreenPos();
            const float size = ImGui::GetFrameHeight();
            increase = {position.x + 200 - size / 2, position.y + size / 2};
            decrease = {increase.x - size - ImGui::GetStyle().ItemInnerSpacing.x, increase.y};
            ImGui::SetNextItemWidth(200);
            drafts.inputInt("Rate", current, 1000, 10000, SmGui::StartupIntRange{1000, 2000});
            ImGui::End();
            ImGui::Render();
        };
        const auto click = [&](ImVec2 position) {
            io.AddMousePosEvent(position.x, position.y);
            frame();
            io.AddMouseButtonEvent(0, true);
            frame();
            io.AddMouseButtonEvent(0, false);
            frame();
        };
        frame();
        frame();
        click(increase);
        expect(drafts.ready("Rate") && drafts.integer("Rate", current) == 2000, "increase overshot the rate range");
        current = 1100;
        drafts.clear();
        frame();
        click(decrease);
        expect(drafts.ready("Rate") && drafts.integer("Rate", current) == 1000, "decrease undershot the rate range");
    }

    void testTypedStartupDependencies() {
        SmGui::DrawList recorded;
        SmGui::startRecord(&recorded);
        SmGui::RecordStartupControl({"rtltcp.raw_iq", "Raw IQ", false, 0, 0, {"rtltcp.host", "rtltcp.port"}});
        SmGui::RecordStartupControl({"rtltcp.host", "Host", std::string{}, 0, 1023, {}});
        SmGui::RecordStartupControl({"rtltcp.port", "Port", 1234, 1, 65535, {}});
        SmGui::stopRecord();
        std::vector<uint8_t> bytes(recorded.getSize());
        expect(recorded.store(bytes.data(), bytes.size()) == static_cast<int>(bytes.size()), "could not encode the typed menu");
        SmGui::DrawList menu;
        expect(menu.load(bytes.data(), bytes.size()) == static_cast<int>(bytes.size()), "could not decode the typed menu");

        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        io.Fonts->Build();
        SmGui::init(false);
        SmGui::StartupEdits drafts;
        ImVec2 rawIqCenter;
        const auto frame = [&](std::optional<int> focus = {}) {
            std::string id;
            SmGui::DrawListElem value{};
            bool sync = false;
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({400, 180});
            ImGui::Begin("Typed startup controls");
            if (focus) { ImGui::SetKeyboardFocusHere(*focus); }
            const auto start = ImGui::GetCursorScreenPos();
            const float size = ImGui::GetFrameHeight();
            rawIqCenter = {start.x + size / 2, start.y + size / 2};
            menu.draw(id, value, sync, false, nullptr, nullptr, drafts, false);
            ImGui::End();
            ImGui::Render();
            expect(id.empty(), "typed fields bypassed draft collection");
        };
        frame(1);
        frame();
        io.AddInputCharactersUTF8("new.example");
        frame();
        frame(2);
        frame();
        drafts.markSubmitted("rtltcp.host");
        io.AddInputCharactersUTF8("2345");
        frame();
        io.AddMousePosEvent(rawIqCenter.x, rawIqCenter.y);
        frame();
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        frame();

        std::vector<SmGui::StartupChange> changes;
        expect(drafts.collect(menu, changes, true).empty() && changes.size() == 1 && changes[0].id == "rtltcp.port",
               "a pending host blocked the independent port or released the dependent checkbox");
        expect(drafts.collect(menu, changes).empty() && changes.size() == 3 &&
               changes[0].id == "rtltcp.host" && changes[1].id == "rtltcp.port" && changes[2].id == "rtltcp.raw_iq",
               "Play used presentation order instead of the typed prerequisite order");
    }

    void testMenuValidationRejectsIncompleteRecords() {
        SmGui::DrawList unmatched;
        unmatched.pushStep(SmGui::DRAW_STEP_BEGIN_GROUP, false);
        std::vector<uint8_t> bytes(unmatched.getSize());
        expect(unmatched.store(bytes.data(), bytes.size()) > 0, "could not encode the incomplete menu");
        SmGui::DrawList decoded;
        expect(decoded.load(bytes.data(), bytes.size()) < 0, "an incomplete group passed the menu validator");

        SmGui::DrawList missingDependency;
        SmGui::startRecord(&missingDependency);
        SmGui::RecordStartupControl({"rtltcp.raw_iq", "Raw IQ", false, 0, 0, {"rtltcp.port"}});
        SmGui::stopRecord();
        bytes.resize(missingDependency.getSize());
        expect(missingDependency.store(bytes.data(), bytes.size()) > 0, "could not encode the incomplete startup model");
        expect(decoded.load(bytes.data(), bytes.size()) < 0, "a missing startup prerequisite passed menu validation");
    }

    void testRemoteFloatInputFormatSuffix() {
        const auto accepts = [](const char* format) {
            SmGui::DrawList recorded;
            SmGui::init(true);
            SmGui::startRecord(&recorded);
            float gain = 12.5f;
            double rate = 123.5;
            SmGui::InputFloat("Gain", &gain, 0.0f, 0.0f, format);
            SmGui::InputDouble("Rate", &rate, 0.0, 0.0, format);
            SmGui::stopRecord();
            SmGui::init(false);

            std::vector<uint8_t> bytes(recorded.getSize());
            const int size = static_cast<int>(bytes.size());
            expect(recorded.store(bytes.data(), size) == size, "could not encode the numeric input formats");
            SmGui::DrawList received;
            return received.load(bytes.data(), size) == size;
        };
        expect(accepts("%.2f"), "a plain numeric format was rejected");
        expect(accepts("%.1f dB"), "a numeric format with a literal unit suffix was rejected");
        expect(!accepts("%.1f %.1f"), "a suffix containing a second conversion passed validation");
    }

    void testStartupEditsBeforeStart(bool accept) {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "startup test handshake was not published");

        Client::MenuAction host{};
        host.id = "Startup host";
        host.value.type = SmGui::DRAW_LIST_ELEM_TYPE_STRING;
        host.value.str = "new.example";
        host.startupSource = 0;
        Client::MenuAction port{};
        port.id = "Startup port";
        port.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        port.value.i = 2345;
        port.startupSource = 0;
        const auto run = session.play(7100000.0, {host, port});
        expect(run != 0, "the startup batch could not be queued");

        const auto expectActionAndTune = [&](const std::string& id) {
            const auto payload = peer.expectCommand(COMMAND_UI_ACTION);
            expect(!payload.empty() && payload.front() && std::search(payload.begin(), payload.end(), id.begin(), id.end()) != payload.end(),
                   "Play sent the wrong startup field or failed to request a reply");
            peer.expectTune(7100000.0);
            peer.ack(COMMAND_SET_FREQUENCY);
            peer.expectQuiet();
        };
        expectActionAndTune(host.id);
        peer.menuReply(COMMAND_UI_ACTION, 0, "new.example");
        expectActionAndTune(port.id);
        peer.menuReply(COMMAND_UI_ACTION, 0, "new.example", accept ? 2345 : 1234);
        if (accept) {
            peer.expectCommand(COMMAND_START);
            peer.expectCommand(COMMAND_GET_UI);
        }
        else {
            peer.expectCommand(COMMAND_GET_UI);
            peer.menuReply(COMMAND_GET_UI, 0, "new.example");
            Session::PlaybackFailure failure;
            expect(waitFor([&] { return session.takePlaybackFailure(failure); }) && failure.playbackId == run,
                   "the server rejected a startup field without failing Play");
            peer.expectQuiet();
        }
    }

    void testRejectedStartupBlurEdit() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "startup test handshake was not published");

        Client::MenuAction action{};
        action.id = "Startup port";
        action.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        action.value.i = 70000;
        action.startupSource = 0;
        action.syncRequired = true;
        expect(session.queueMenuAction(std::move(action)), "could not queue the blur edit");
        peer.expectCommand(COMMAND_UI_ACTION);
        peer.menuReply(COMMAND_UI_ACTION, 0);
        Client::MenuAction rejected;
        expect(waitFor([&] { return session.takeRejectedStartupEdit(rejected); }) &&
               rejected.id == "Startup port" && rejected.value.i == 70000,
               "the session did not report the rejected blur edit");
        std::string dropped;
        expect(!session.takeDroppedMenuAction(dropped), "a rejected value was reported as a removed control");
        peer.expectQuiet();
    }

    void testTypedStartupPlay(bool accept) {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet(true, 0, true);
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "typed startup handshake did not finish");

        Client::MenuAction port{};
        port.id = "rtltcp.port";
        port.value.type = SmGui::DRAW_LIST_ELEM_TYPE_INT;
        port.value.i = 2345;
        port.startupSource = 0;
        port.typedStartup = true;
        const auto run = session.play(7100000.0, {port});
        expect(run != 0, "could not queue typed startup and Play");

        const auto payload = peer.expectCommand(COMMAND_SET_STARTUP_CONTROL);
        int32_t source = -1;
        expect(payload.size() > sizeof source, "missing typed startup target");
        std::memcpy(&source, payload.data(), sizeof source);
        SmGui::DrawListElem id{};
        const int idSize = SmGui::DrawList::loadItem(id, payload.data() + sizeof source, payload.size() - sizeof source);
        expect(source == 0 && idSize > 0 && id.str == port.id, "typed startup did not send the stable control ID");
        const auto offset = sizeof source + idSize;
        SmGui::DrawListElem value{};
        expect(SmGui::DrawList::loadItem(value, payload.data() + offset, payload.size() - offset) > 0 &&
               value.type == SmGui::DRAW_LIST_ELEM_TYPE_INT && value.i == 2345, "typed startup did not send the port as an integer");
        peer.expectTune(7100000.0);
        peer.ack(COMMAND_SET_FREQUENCY);
        peer.expectQuiet();

        const std::string rejection = "The endpoint is locked";
        peer.typedMenuReply(COMMAND_SET_STARTUP_CONTROL, accept ? "" : rejection.c_str(), "old.example", accept ? 2345 : 1234);
        if (accept) {
            peer.expectCommand(COMMAND_START);
            peer.expectCommand(COMMAND_GET_UI);
        }
        else {
            peer.expectCommand(COMMAND_GET_UI);
            peer.typedMenuReply(COMMAND_GET_UI);
            Session::PlaybackFailure failure;
            expect(waitFor([&] { return session.takePlaybackFailure(failure); }) &&
                   failure.playbackId == run && failure.reason == rejection, "Play lost the explicit rejection from the server");
            peer.expectQuiet();
        }
    }

    enum class ConnectReply { Started, StaleButton, EndpointRejected };

    void testConnectWithFocusedPort(const char* endpoint, ConnectReply reply) {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet(true, 0, true, endpoint);
        auto& session = *owner.session;
        expect(waitFor([&] { return session.client() != nullptr; }), "Connect test handshake did not finish");
        auto& client = *session.client();

        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        io.Fonts->Build();
        SmGui::init(false);
        ImVec2 connectCenter;
        bool waitingForSync = false;
        const auto frame = [&](std::optional<int> focus = {}) {
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({400, 180});
            ImGui::Begin("Connect receiver");
            if (focus) { ImGui::SetKeyboardFocusHere(*focus); }
            auto action = client.drawMenu(waitingForSync, false);
            const auto min = ImGui::GetItemRectMin();
            const auto max = ImGui::GetItemRectMax();
            connectCenter = {(min.x + max.x) / 2, (min.y + max.y) / 2};
            ImGui::End();
            ImGui::Render();
            return action;
        };
        frame(1);
        frame();
        io.AddInputCharactersUTF8("new.example");
        frame();
        frame(2);
        frame();
        io.AddInputCharactersUTF8("2345");
        frame();
        expect(ImGui::IsAnyItemActive(), "the Port field lost focus before Connect");
        waitingForSync = true;
        io.AddMousePosEvent(connectCenter.x, connectCenter.y);
        frame();
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        auto action = frame();
        const std::string prefix = endpoint;
        expect(action && action->startupAction && action->id == prefix + ".connect", "Connect did not emit a startup action");
        std::vector<Client::MenuAction> edits;
        expect(client.collectStartupEdits(edits, false, &*action).empty() && edits.size() == 2 &&
               edits[0].id == prefix + ".host" && edits[0].value.str == "new.example" &&
               edits[1].id == prefix + ".port" && edits[1].value.i == 2345,
               "Connect failed to collect both endpoint drafts");
        expect(session.queueStartupAction(std::move(*action), std::move(edits)), "could not queue Connect");

        const auto expectAction = [&](Command command, const std::string& id) {
            const auto payload = peer.expectCommand(command);
            expect(std::search(payload.begin(), payload.end(), id.begin(), id.end()) != payload.end(),
                   "the remote startup action sent the wrong control");
        };
        expectAction(COMMAND_SET_STARTUP_CONTROL, prefix + ".host");
        peer.expectQuiet();
        expect(!session.play(7100000.0), "Play overtook the Connect batch");
        peer.typedMenuReply(COMMAND_SET_STARTUP_CONTROL, "", "new.example", 1234, endpoint);
        expectAction(COMMAND_SET_STARTUP_CONTROL, prefix + ".port");
        peer.expectQuiet();
        const bool portAccepted = reply != ConnectReply::EndpointRejected;
        const std::string rejection = "The endpoint is locked";
        peer.typedMenuReply(COMMAND_SET_STARTUP_CONTROL, portAccepted ? "" : rejection.c_str(), "new.example",
                            portAccepted ? 2345 : 1234, endpoint, reply != ConnectReply::StaleButton);
        if (portAccepted) {
            const auto payload = peer.expectCommand(COMMAND_RUN_STARTUP_ACTION);
            int32_t source = -1;
            expect(payload.size() > sizeof source, "Connect omitted the selected source");
            std::memcpy(&source, payload.data(), sizeof source);
            SmGui::DrawListElem id{};
            const int size = SmGui::DrawList::loadItem(id, payload.data() + sizeof source, payload.size() - sizeof source);
            expect(source == 0 && size > 0 && sizeof source + size == payload.size() &&
                   id.type == SmGui::DRAW_LIST_ELEM_TYPE_STRING && id.str == prefix + ".connect",
                   "Connect did not identify the expected source and action");
            const bool stale = reply == ConnectReply::StaleButton;
            const std::string staleReason = "A receiver connection is already active or pending";
            peer.typedMenuReply(COMMAND_RUN_STARTUP_ACTION, stale ? staleReason.c_str() : "", "new.example", 2345,
                                endpoint, false);
            expect(waitFor([&] { return !session.startupActionPending(); }), "Connect stayed locked after acknowledgement");
            std::string error;
            if (stale) {
                expect(waitFor([&] { return session.takeStartupActionError(error); }) && error == staleReason,
                       "Connect lost the server's rejection of the stale action");
            }
            else { expect(!session.takeStartupActionError(error), "an accepted Connect reported an error"); }
        }
        else {
            std::string error;
            expect(waitFor([&] { return session.takeStartupActionError(error); }) && error == rejection,
                   "Connect lost the endpoint rejection");
            peer.expectQuiet();
            expect(!session.startupActionPending(), "rejected Connect stayed locked");
        }
    }

    void testRemoteSourceComboClosesOnPlay() {
        Fixture fixture;
        auto output = std::make_shared<Session::Stream>(8192);
        Owner owner{Session::open("127.0.0.1", fixture.port, false, std::nullopt, output)};
        auto peer = fixture.accept();
        peer.greet();
        expect(waitFor([&] { return owner.session->client() != nullptr; }), "no client for the remote selector test");
        auto& client = *owner.session->client();

        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        unsigned char* pixels;
        int width, height;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        SmGui::init(false);

        const auto frame = [&](bool locked, bool open) {
            io.DeltaTime = 1.0f / 60;
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({300, 240});
            ImGui::Begin("Remote");
            const ImGuiID popup = ImHashStr("##ComboPopup", 0, ImGui::GetID(SERVER_SOURCE_SELECTOR_ID));
            if (open) { ImGui::OpenPopupEx(popup); }
            const auto action = client.drawMenu(false, locked);
            const bool isOpen = ImGui::IsPopupOpen(popup, ImGuiPopupFlags_None);
            ImGui::End();
            ImGui::Render();
            expect(!action, "drawing the source selector emitted a selection");
            return isOpen;
        };

        frame(false, false);
        expect(frame(false, true), "could not open the remote source combo while stopped");
        expect(!frame(true, false), "locking the source selector left the popup open");
        expect(frame(false, true), "unlocking the source selector did not restore the popup");
    }
}

int main(int argc, char** argv) {
    // ctest runs the groups that wait for time limits as programs of their own.
    // Without arguments every group runs.
    struct Group {
        std::string flag;
        uint16_t firstPort;
        void (*run)();
    };
    const Group groups[] = {
        { "--session", 25030, [] {
            testConnectionDiagnostics();
            testRecoverableSourceFailure();
            testSampleRateBoundary();
            testRemoteState();
            testFirstIqTimeoutKeepsConnection();
            testMenuActionPrecedesStart();
            testMenuQueueCoalescing();
            testDisabledWidgetIgnoresDiff();
            testDisabledDiffIsReported();
            testRemoteInputFlagsAreReserved();
            testRemoteSourceComboClosesOnPlay();
        } },
        { "--startup-draft", 25030, [] {
            testStartupDraftWhileFocused(0);
            testStartupDraftWhileFocused(1000);
            testStartupIntButtonsStayInRange();
            testTypedStartupDependencies();
            testMenuValidationRejectsIncompleteRecords();
            testRemoteFloatInputFormatSuffix();
        } },
        { "--startup-ordering", 25030, [] {
            testStartupEditsBeforeStart(true);
            testStartupEditsBeforeStart(false);
            testRejectedStartupBlurEdit();
            testTypedStartupPlay(true);
            testTypedStartupPlay(false);
            testConnectWithFocusedPort("spyserver", ConnectReply::Started);
            testConnectWithFocusedPort("rfspace", ConnectReply::StaleButton);
            testConnectWithFocusedPort("rfspace", ConnectReply::EndpointRejected);
        } },
        { "--playback", 25050, testPlayback },
        { "--late-ack", 25070, testMissingTuneAck },
    };
    const std::vector<std::string> wanted(argv + 1, argv + argc);
    for (const auto& flag : wanted) {
        if (std::none_of(std::begin(groups), std::end(groups), [&](const Group& g) { return g.flag == flag; })) {
            std::cerr << "unknown test group " << flag << '\n';
            return 2;
        }
    }
    int failures = 0;
    for (const auto& group : groups) {
        if (!wanted.empty() && std::find(wanted.begin(), wanted.end(), group.flag) == wanted.end()) { continue; }
        firstTestPort = group.firstPort;
        failures += test_support::run(("SDRIAK Server " + group.flag.substr(2)).c_str(), group.run);
    }
    return failures == 0 ? 0 : 1;
}
