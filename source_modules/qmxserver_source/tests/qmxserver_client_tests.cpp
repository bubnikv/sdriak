#include "qmxserver_enet.h"
#include "qmxserver_client.h"
#include "qmxserver_playback.h"
#include "test_support.h"

#include <algorithm>
#include <array>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;
    using Session = qmxserver::Client::Session;
    using Playback = qmxserver::Playback;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        do {
            if (ready()) { return true; }
            std::this_thread::sleep_for(2ms);
        } while (Clock::now() < deadline);
        return false;
    }

    class Fixture {
    public:
        explicit Fixture(int channels = 2, const char* address = "127.0.0.1") {
            ENetAddress loopback{};
            expect(enet_address_set_host_ip(&loopback, address) == 0, "could not create a loopback address");
            host = enet_host_create(&loopback, 1, channels, 0, 0);
            expect(host != nullptr, "could not bind the loopback ENet fixture");
            port = host->address.port;
        }
        ~Fixture() { enet_host_destroy(host); }

        bool waitForDatagram() const {
            enet_uint32 ready = ENET_SOCKET_WAIT_RECEIVE;
            return enet_socket_wait(host->socket, &ready, 2000) == 0 && (ready & ENET_SOCKET_WAIT_RECEIVE);
        }

        void pump() {
            ENetEvent event{};
            const int status = enet_host_service(host, &event, 2);
            expect(status >= 0, "fixture transport failed");
            if (status == 0) { return; }
            if (event.type == ENET_EVENT_TYPE_CONNECT) { peer = event.peer; ++connections; }
            else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                std::unique_ptr<ENetPacket, decltype(&enet_packet_destroy)> packet(event.packet, enet_packet_destroy);
                expect(event.channelID == qmxserver::kCatChannel && packet->dataLength == 10
                       && packet->data[0] == 0 && packet->data[1] == 0, "invalid CAT wire message");
                uint64_t frequency = 0;
                for (size_t i = 0; i < 8; ++i) { frequency |= uint64_t(packet->data[2 + i]) << (8 * i); }
                commands.push_back(frequency);
                enet_host_flush(host);
            }
        }

        void sendIq(uint8_t channel = qmxserver::kIqChannel, size_t size = sizeof(qmxserver::IqBlock),
                    enet_uint32 flags = ENET_PACKET_FLAG_RELIABLE) {
            qmxserver::IqBlock iq;
            for (size_t i = 0; i < iq.size(); i += 2) {
                iq[i] = 16384;
                iq[i + 1] = -16384;
            }
            ENetPacket* packet = enet_packet_create(iq.data(), size, flags);
            expect(packet != nullptr, "could not allocate fixture IQ");
            if (enet_peer_send(peer, channel, packet) != 0) {
                enet_packet_destroy(packet);
                throw std::runtime_error("could not send fixture IQ");
            }
            enet_host_flush(host);
        }

        void disconnect() {
            enet_peer_disconnect(peer, 0);
            enet_host_flush(host);
        }

        void setChannelLimit(size_t limit) { enet_host_channel_limit(host, limit); }

        uint16_t port = 0;
        int connections = 0;
        std::vector<uint64_t> commands;

    private:
        qmxserver::EnetRuntime runtime;
        ENetHost* host = nullptr;
        ENetPeer* peer = nullptr;
    };

    qmxserver::Client& admit(Fixture& fixture, Session& session) {
        expect(waitFor([&] {
            fixture.pump();
            return (fixture.connections && session.client()) || session.error();
        }), "ENet admission did not finish");
        if (session.error()) { throw std::runtime_error(*session.error()); }
        return *session.client();
    }

    void cancelAndStreamWithBackpressure() {
        Fixture silent;
        auto output = std::make_shared<qmxserver::Client::Stream>(128);
        auto cancelled = qmxserver::Client::openSession("127.0.0.1", silent.port, output);
        expect(silent.waitForDatagram() && !cancelled->client(), "silent peer was admitted");
        cancelled.reset();

        Fixture fixture;
        auto session = qmxserver::Client::openSession("127.0.0.1", fixture.port, output);
        auto& client = admit(fixture, *session);
        // The unsolicited packet must not leave an IQ ACK readable on the
        // server socket when the test waits for the first CAT packet.
        fixture.sendIq(qmxserver::kIqChannel, sizeof(qmxserver::IqBlock), ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT);
        expect(output->read_for(60ms) == 0 && !client.receivedIq(), "IQ was published before the initial tune");

        client.setFrequency(7100000);
        expect(fixture.waitForDatagram(), "initial tune did not reach the fixture");
        // Do not service the peer or acknowledge the first command while
        // newer frequencies are submitted.
        client.setFrequency(7200000);
        std::this_thread::sleep_for(45ms);
        client.setFrequency(7300000);
        std::this_thread::sleep_for(45ms);
        client.setFrequency(7400000);
        expect(waitFor([&] { fixture.pump(); return fixture.commands.size() >= 2 && client.initialTuneDelivered(); }),
               "reliable CAT transport did not release the pending tune");
        expect(fixture.commands == std::vector<uint64_t>{7100000, 7400000}, "superseded tunes reached the peer");

        fixture.sendIq(qmxserver::kIqChannel, sizeof(qmxserver::IqBlock) - 2);
        fixture.sendIq(qmxserver::kCatChannel);
        expect(output->read_for(60ms) == 0 && !client.receivedIq(), "malformed or wrong-channel IQ started playback");
        fixture.sendIq();
        expect(output->read_for(1s) == 128 && output->readBuf[0].re == 0.5f && output->readBuf[0].im == -0.5f,
               "valid IQ was not converted or split to stream capacity");
        expect(waitFor([&] { return client.receivedIq(); }), "the first DSP swap did not mark IQ ready");

        // Leave the reader holding its block and saturate the IQ queue.
        for (int i = 0; i < 28; ++i) {
            fixture.sendIq();
            fixture.pump();
        }
        expect(waitFor([&] { fixture.pump(); return client.droppedIqBlocks() > 0; }),
               "backpressure did not exercise the bounded IQ buffer");
        client.setFrequency(7550000);
        expect(waitFor([&] { fixture.pump(); return fixture.commands.size() == 3; })
               && fixture.commands.back() == 7550000, "DSP backpressure stalled CAT traffic");

        fixture.disconnect();
        expect(waitFor([&] { fixture.pump(); return client.failureReason() != nullptr; }) && client.connectionLost(),
               "peer loss was hidden from the control owner");
        session.reset();
        output->flush();

        auto fresh = qmxserver::Client::openSession("127.0.0.1", fixture.port, output);
        expect(waitFor([&] {
            fixture.pump();
            return (fixture.connections == 2 && fresh->client()) || fresh->error();
        }) && fresh->client(), "an old session held the replacement connection");
        expect(!fresh->client()->receivedIq() && output->read_for(50ms) == 0, "stale IQ reached the next session");
    }

    // An unacknowledged tune is reported as overdue and leaves the session
    // to ENet, which resends it. The acknowledgement clears the report.
    void overdueTuneKeepsSession() {
        Fixture fixture;
        auto output = std::make_shared<qmxserver::Client::Stream>(128);
        auto session = qmxserver::Client::openSession("127.0.0.1", fixture.port, output);
        auto& client = admit(fixture, *session);
        client.setFrequency(7100000);
        expect(fixture.waitForDatagram(), "initial tune did not reach the fixture");
        expect(waitFor([&] { return client.tuneOverdue(); }, 7s), "an unacknowledged tune was not reported");
        expect(!client.failureReason() && session->client() == &client, "an overdue tune ended the session");
        expect(waitFor([&] { fixture.pump(); return client.initialTuneDelivered(); }), "the resent tune was not delivered");
        expect(waitFor([&] { return !client.tuneOverdue(); }), "the acknowledgement did not clear the overdue report");
    }

    void invalidAdmission() {
        auto output = std::make_shared<qmxserver::Client::Stream>(128);
        Fixture iqOnly(1);
        auto wrongChannels = qmxserver::Client::openSession("127.0.0.1", iqOnly.port, output);
        expect(waitFor([&] { iqOnly.pump(); return wrongChannels->error() != nullptr; })
               && wrongChannels->error()->find("CAT channel") != std::string::npos && !wrongChannels->client(),
               "a server without the CAT channel was admitted");
        wrongChannels.reset();

        Fixture silent;
        auto timedOut = qmxserver::Client::openSession("127.0.0.1", silent.port, output);
        expect(silent.waitForDatagram(), "did not attempt the silent ENet connection");
        expect(waitFor([&] { return timedOut->error() != nullptr; }, 6s)
               && timedOut->error()->find("timed out") != std::string::npos && !timedOut->client(),
               "a silent ENet handshake did not time out");
    }

    void firstConnectionFailureStops() {
        Fixture iqOnly(1);
        Playback playback;
        auto output = std::make_shared<qmxserver::Client::Stream>(qmxserver::kIqSamples);
        Clock::time_point now{};
        playback.start("127.0.0.1", iqOnly.port, output);
        expect(waitFor([&] {
            iqOnly.pump();
            playback.tick(now);
            return playback.state() == Playback::State::Idle;
        }), "initial admission failure did not stop Play");
        playback.tick(now + 30s);
        expect(playback.state() == Playback::State::Idle && playback.reconnectAttempt() == 0 &&
               playback.error().find("CAT channel") != std::string::npos,
               "initial failure retried or lost its playback error");
    }

    void reconnectPlayback() {
        Fixture fixture;
        Playback playback;
        auto output = std::make_shared<qmxserver::Client::Stream>(qmxserver::kIqSamples);
        Clock::time_point now{};
        auto tick = [&] {
            fixture.pump();
            playback.tick(now);
        };

        playback.setFrequency(7100000);
        playback.start("127.0.0.1", fixture.port, output);
        expect(waitFor([&] { tick(); return fixture.commands.size() == 1; }) && fixture.commands.back() == 7100000,
               "initial connection did not tune");
        fixture.sendIq();
        expect(waitFor([&] { tick(); return playback.state() == Playback::State::Streaming; }),
               "initial IQ did not start Play");
        expect(output->read_for(1s) == qmxserver::kIqSamples, "initial IQ was not published to the stream");
        output->flush();

        fixture.disconnect();
        expect(waitFor([&] { tick(); return playback.state() == Playback::State::Reconnecting; }),
               "stream loss did not start reconnecting");
        playback.setFrequency(7200000);

        constexpr std::array delays{1s, 2s, 4s, 8s, 10s, 10s};
        for (size_t i = 0; i < delays.size(); ++i) {
            const auto attempt = i + 1;
            expect(playback.state() == Playback::State::Reconnecting && playback.reconnectAttempt() == attempt &&
                   playback.error().empty(), "reconnect attempt changed Play state or reported a playback failure");
            const auto commands = fixture.commands.size();
            now += delays[i] - 1ms;
            expect(!waitFor([&] {
                tick();
                return playback.reconnectAttempt() != attempt || fixture.commands.size() != commands;
            }, 80ms), "reconnect started before the backoff expired");
            now += 1ms;

            if (i == 0) {
                expect(waitFor([&] { tick(); return fixture.commands.size() == commands + 1; }),
                       "first reconnect did not tune after a second");
                expect(waitFor([&] {
                    tick();
                    if (playback.reconnectAttempt() != attempt) { return true; }
                    now += 1s;
                    return false;
                }) && playback.reconnectAttempt() == 2, "reconnect without IQ did not schedule another attempt");
                fixture.setChannelLimit(1);
            }
            else if (i + 1 < delays.size()) {
                expect(waitFor([&] { tick(); return playback.reconnectAttempt() == attempt + 1; }),
                       "failed ENet admission did not schedule the next reconnect");
                if (i + 2 == delays.size()) { fixture.setChannelLimit(2); }
            }
            else {
                expect(waitFor([&] { tick(); return fixture.commands.size() == commands + 1; }) &&
                       fixture.commands.back() == 7200000, "recovered connection did not use the latest tune");
                fixture.sendIq();
                expect(waitFor([&] { tick(); return playback.state() == Playback::State::Streaming; }),
                       "reconnect did not resume playback after IQ returned");
                expect(output->read_for(1s) == qmxserver::kIqSamples && output->readBuf[0].re == 0.5f,
                       "recovered connection did not publish IQ");
                output->flush();
            }
        }

        fixture.disconnect();
        expect(waitFor([&] { tick(); return playback.state() == Playback::State::Reconnecting; }) &&
               playback.reconnectAttempt() == 1, "recovery did not reset the attempt count");
        playback.stop();
        const auto connections = fixture.connections;
        now += 30s;
        expect(!waitFor([&] { tick(); return fixture.connections != connections; }, 80ms) &&
               playback.state() == Playback::State::Idle && playback.reconnectAttempt() == 0,
               "Stop did not cancel the pending reconnect");
    }

    void ipv6Loopback() {
        Fixture fixture(2, "::1");
        auto output = std::make_shared<qmxserver::Client::Stream>(128);
        auto connection = qmxserver::Client::openSession("::1", fixture.port, output);
        auto& client = admit(fixture, *connection);
        client.setFrequency(7100000);
        expect(waitFor([&] { fixture.pump(); return client.initialTuneDelivered(); }),
               "CAT tune failed on IPv6 loopback");
    }
}

int main() {
    return test_support::run("qmxserver_client_tests", [] {
        cancelAndStreamWithBackpressure();
        invalidAdmission();
        overdueTuneKeepsSession();
        firstConnectionFailureStops();
        reconnectPlayback();
        ipv6Loopback();
    });
}
