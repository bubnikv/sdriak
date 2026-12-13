#include "sdriak_server_session.h"
#include "test_support.h"

#include <imgui/imgui_internal.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <thread>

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

        void greet(bool sendRate = true, uint32_t capabilities = 0) {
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
            ack(COMMAND_GET_UI);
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

    struct Fixture {
        uint16_t port = 25030;
        std::shared_ptr<net::Listener> listener;

        Fixture() {
            for (; port < 25050; ++port) {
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

    void testEndpointDraftWhileSyncing() {
        std::unique_ptr<ImGuiContext, decltype(&ImGui::DestroyContext)> context(ImGui::CreateContext(), ImGui::DestroyContext);
        auto& io = ImGui::GetIO();
        io.DisplaySize = {640, 480};
        io.IniFilename = nullptr;
        unsigned char* pixels;
        int width, height;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        SmGui::init(false);

        SmGui::DrawList menu;
        menu.pushStep(SmGui::DRAW_STEP_INPUT_TEXT, true);
        menu.pushString("##host");
        menu.pushString("");
        menu.pushInt(128);
        menu.pushInt(ImGuiInputTextFlags_EnterReturnsTrue);

        Client::MenuAction action{};
        const auto frame = [&](bool focus = false) {
            action = {};
            io.DeltaTime = 1.0f / 60;
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({300, 160});
            ImGui::Begin("Remote");
            if (focus) { ImGui::SetKeyboardFocusHere(); }
            menu.draw(action.id, action.value, action.syncRequired, true);
            ImGui::End();
            ImGui::Render();
        };

        frame(true);
        frame();
        io.AddInputCharactersUTF8("loopback.example");
        frame();
        expect(action.id.empty(), "typing sent an uncommitted endpoint edit");
        io.AddKeyEvent(ImGuiKey_Enter, true);
        frame();
        expect(action.id == "##host" && action.value.str == "loopback.example" && action.syncRequired,
               "typing during a pending resync lost the committed endpoint");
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
        original.pushStep(SmGui::DRAW_STEP_INPUT_INT, true, true);
        original.pushString("Port");
        original.pushInt(1234);
        original.pushInt(step);
        original.pushInt(10 * step);
        original.pushInt(0);
        const int size = original.getSize();
        std::vector<uint8_t> bytes(size);
        expect(original.store(bytes.data(), size) == size, "could not encode the startup fields");
        SmGui::DrawList menu;
        expect(menu.load(bytes.data(), size) == size, "could not decode the startup fields");

        SmGui::StartupEdits drafts;
        const auto frame = [&](std::optional<int> focus = {}, bool locked = false) {
            std::string id;
            SmGui::DrawListElem value{};
            bool sync = false;
            ImGui::NewFrame();
            ImGui::Begin("Startup settings");
            if (locked) { ImGui::ClearActiveID(); }
            if (focus) { ImGui::SetKeyboardFocusHere(*focus); }
            menu.draw(id, value, sync, true, nullptr, nullptr, drafts, locked);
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
        std::string rejected;
        expect(waitFor([&] { return session.takeDroppedMenuAction(rejected); }) && rejected == "Startup port",
               "the session did not report the rejected blur edit");
        peer.expectQuiet();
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
    if (argc == 2 && std::string(argv[1]) == "--startup-draft") {
        return test_support::run("Startup draft", [] {
            testStartupDraftWhileFocused(0);
            testStartupDraftWhileFocused(1000);
        });
    }
    if (argc == 2 && std::string(argv[1]) == "--startup-ordering") {
        return test_support::run("Startup ordering", [] {
            testStartupEditsBeforeStart(true);
            testStartupEditsBeforeStart(false);
            testRejectedStartupBlurEdit();
        });
    }
    return test_support::run("SDRIAK Server session", [] {
        testPlayback();
        testRecoverableSourceFailure();
        testSampleRateBoundary();
        testRemoteState();
        testMissingTuneAck();
        testFirstIqTimeoutKeepsConnection();
        testMenuActionPrecedesStart();
        testMenuQueueCoalescing();
        testDisabledWidgetIgnoresDiff();
        testDisabledDiffIsReported();
        testEndpointDraftWhileSyncing();
        testStartupDraftWhileFocused(0);
        testStartupDraftWhileFocused(1000);
        testStartupEditsBeforeStart(true);
        testStartupEditsBeforeStart(false);
        testRejectedStartupBlurEdit();
        testRemoteSourceComboClosesOnPlay();
    });
}
