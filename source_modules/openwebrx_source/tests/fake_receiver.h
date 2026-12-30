// A scripted OpenWebRX+ receiver on a loopback port.
#pragma once

#include "owrx_session.h"
#include "test_support.h"

#include <utils/base64.h>
#include <utils/net.h>
#include <utils/proto/picohash.h>

#include <array>
#include <string>
#include <string_view>
#include <thread>

namespace fake_receiver {
    using namespace std::chrono_literals;
    using test_support::expect;
    using Clock = owrx::Session::Clock;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 3s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return ready();
    }

    struct Peer {
        std::shared_ptr<net::Socket> socket;
        std::string input;

        void receive(Clock::time_point deadline) {
            std::array<uint8_t, 2048> chunk;
            const int size = socket->recv(chunk.data(), chunk.size(), false, 25);
            expect(socket->isOpen() && Clock::now() < deadline, "loopback peer timed out reading data");
            if (size > 0) { input.append(reinterpret_cast<char*>(chunk.data()), size); }
        }

        std::string take(size_t size) {
            const auto deadline = Clock::now() + 2s;
            while (input.size() < size) { receive(deadline); }
            auto data = input.substr(0, size);
            input.erase(0, size);
            return data;
        }

        void write(std::string_view bytes) {
            const auto deadline = Clock::now() + 2s;
            while (!bytes.empty()) {
                const int count = socket->send(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
                expect(socket->isOpen() && Clock::now() < deadline, "loopback peer timed out sending data");
                if (count > 0) { bytes.remove_prefix(count); }
                else { std::this_thread::sleep_for(2ms); }
            }
        }

        void upgrade() {
            const auto end = input.find("\r\n\r\n");
            expect(end != std::string::npos, "missing upgrade request");
            const auto headers = take(end + 4);
            const std::string label = "Sec-WebSocket-Key: ";
            const auto key = headers.find(label);
            expect(key != std::string::npos, "missing WebSocket key");
            const auto begin = key + label.size();
            const auto material = headers.substr(begin, headers.find("\r\n", begin) - begin) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            _picohash_sha1_ctx_t sha;
            _picohash_sha1_init(&sha);
            _picohash_sha1_update(&sha, material.data(), material.size());
            uint8_t digest[PICOHASH_SHA1_DIGEST_LENGTH];
            _picohash_sha1_final(&sha, digest);
            write("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  "Sec-WebSocket-Accept: " + base64::encode(digest, sizeof(digest)) + "\r\n\r\n");
        }

        std::string readText() {
            const auto header = take(2);
            expect(uint8_t(header[0]) == 0x81 && (header[1] & 0x80), "expected a masked text message");
            const auto len = header[1] & 0x7f;
            expect(len < 126, "unexpected long command");
            const auto key = take(4);
            auto text = take(len);
            for (size_t i = 0; i < text.size(); ++i) { text[i] ^= key[i % 4]; }
            return text;
        }

        void send(uint8_t opcode, const std::string& data) {
            std::string framed(1, static_cast<char>(0x80 | opcode));
            if (data.size() < 126) { framed.push_back(static_cast<char>(data.size())); }
            else {
                framed.push_back(126);
                framed.push_back(static_cast<char>(data.size() >> 8));
                framed.push_back(static_cast<char>(data.size()));
            }
            write(framed + data);
        }

        void sendIq() { send(2, std::string(1, '\x06') + std::string(4 * 224, '\0')); }

        void greet(const std::string& modes = R"(["iq"])") {
            upgrade();
            expect(readText().find("SERVER DE CLIENT") == 0, "missing OpenWebRX greeting");
            send(1, "CLIENT DE SERVER server=openwebrx version=v1.2.131");
            expect(nlohmann::json::parse(readText())["params"]["hd_output_rate"] == 48000, "incorrect IQ rate request");
            send(1, R"({"type":"config","value":{"center_freq":7100000,"samp_rate":96000,"fft_size":256,"audio_compression":"none"}})");
            send(1, R"({"type":"modes","value":)" + modes + "}");
        }
    };

    struct Server {
        uint16_t port;
        std::shared_ptr<net::Listener> listener;

        // Each test program has its own 20 ports.
        explicit Server(uint16_t firstPort) : port(firstPort) {
            for (; port < firstPort + 20; ++port) {
                try { listener = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve an OpenWebRX+ loopback port");
        }

        Peer accept() {
            Peer peer{listener->accept(nullptr, 4000), {}};
            expect(bool(peer.socket), "the receiver worker did not reach the fixture");
            const auto deadline = Clock::now() + 2s;
            while (peer.input.find("\r\n\r\n") == std::string::npos) { peer.receive(deadline); }
            expect(peer.input.find("GET /ws/ ") == 0, "incorrect OpenWebRX socket path");
            return peer;
        }

        std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }
    };
}
