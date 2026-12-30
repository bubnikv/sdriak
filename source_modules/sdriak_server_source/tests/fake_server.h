// A scripted SDRIAK server on a loopback port.
#pragma once

#include "sdriak_server_session.h"
#include "test_support.h"

#include <array>
#include <chrono>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fake_server {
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
    inline uint16_t firstTestPort = 25030;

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
}
