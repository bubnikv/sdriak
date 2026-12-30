// A scripted UberSDR receiver on a loopback port.
#pragma once

#include "test_support.h"
#include "ubersdr_session.h"

#include <utils/base64.h>
#include <utils/net.h>
#include <utils/proto/picohash.h>

#include <array>
#include <string>
#include <string_view>
#include <thread>

namespace fake_receiver {
    using namespace std::chrono_literals;
    using ubersdr::Clock;
    using test_support::expect;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 3s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return ready();
    }

    inline void write(net::Socket& peer, std::string_view data) {
        const auto deadline = Clock::now() + 2s;
        while (!data.empty()) {
            const int len = peer.send(reinterpret_cast<const uint8_t*>(data.data()), data.size());
            expect(peer.isOpen() && Clock::now() < deadline, "test peer could not send data");
            if (len > 0) { data.remove_prefix(len); }
            else { std::this_thread::sleep_for(2ms); }
        }
    }

    struct Request {
        std::shared_ptr<net::Socket> peer;
        std::string headers;

        bool contains(std::string_view text) const { return headers.find(text) != std::string::npos; }

        // Answers the POST to /connection.
        void admit(const std::string& json = R"({"allowed":true,"allowed_iq_modes":["iq48","iq96"],"vfos":2})",
                   const std::string& status = "200 OK") const {
            write(*peer, "HTTP/1.1 " + status + "\r\nConnection: close\r\nContent-Length: " + std::to_string(json.size())
                  + "\r\nContent-Type: application/json\r\n\r\n" + json);
            peer->close();
        }

        void upgrade() const {
            const std::string label = "Sec-WebSocket-Key: ";
            const auto key = headers.find(label);
            expect(key != std::string::npos, "upgrade request has no WebSocket key");
            const auto begin = key + label.size();
            const auto challenge = headers.substr(begin, headers.find("\r\n", begin) - begin) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            _picohash_sha1_ctx_t sha;
            _picohash_sha1_init(&sha);
            _picohash_sha1_update(&sha, challenge.data(), challenge.size());
            uint8_t digest[PICOHASH_SHA1_DIGEST_LENGTH];
            _picohash_sha1_final(&sha, digest);
            write(*peer, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  "Sec-WebSocket-Accept: " + base64::encode(digest, sizeof(digest)) + "\r\n\r\n");
        }

        void sendIq(unsigned rate) const {
            std::string packet = "PCM4";
            packet.push_back(0x38); // Silent IQ, with timestamp, count and metadata.
            packet.append(8, '\0');
            packet.append("\xc0\x03", 2); // 448 interleaved samples as an unsigned varint.
            while (rate >= 128) {
                packet.push_back(static_cast<char>((rate & 127) | 128));
                rate >>= 7;
            }
            packet.push_back(static_cast<char>(rate));
            packet.push_back(2);
            std::string frame{static_cast<char>(0x82), static_cast<char>(packet.size())};
            write(*peer, frame + packet);
        }
    };

    struct Listener {
        // Each test program has its own 20 ports.
        explicit Listener(uint16_t firstPort) : port(firstPort) {
            for (; port < firstPort + 20; ++port) {
                try { socket = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve an UberSDR loopback port");
        }

        Request accept() {
            Request request{socket->accept(nullptr, 4000), {}};
            expect(bool(request.peer), "the client did not reach the loopback peer");
            const auto deadline = Clock::now() + 2s;
            while (!request.contains("\r\n\r\n")) {
                std::array<uint8_t, 2048> data;
                const int size = request.peer->recv(data.data(), data.size(), false, 25);
                expect(request.peer->isOpen() && Clock::now() < deadline, "incomplete HTTP request");
                if (size > 0) { request.headers.append(reinterpret_cast<const char*>(data.data()), size); }
            }
            return request;
        }

        std::string url() const { return "http://127.0.0.1:" + std::to_string(port); }

        uint16_t port;
        std::shared_ptr<net::Listener> socket;
    };
}
