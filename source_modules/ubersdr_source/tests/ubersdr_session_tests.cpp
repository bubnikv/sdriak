#include "ubersdr_session.h"
#include "test_support.h"

#include <utils/base64.h>
#include <utils/net.h>
#include <utils/proto/picohash.h>
#include <utils/session_worker.h>

#include <array>
#include <string_view>
#include <thread>

namespace {
    using namespace std::chrono_literals;
    using ubersdr::Clock;
    using test_support::expect;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 3s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return ready();
    }

    void write(net::Socket& peer, std::string_view data) {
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

        void admit() const {
            const std::string json = R"({"allowed":true,"allowed_iq_modes":["iq48","iq96"],"vfos":2})";
            write(*peer, "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " + std::to_string(json.size())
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
        Listener() {
            for (; port < 24880; ++port) {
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

        uint16_t port = 24860;
        std::shared_ptr<net::Listener> socket;
    };

    void testSession() {
        Listener server;
        SessionWorker primaryWorker, secondaryWorker;
        auto completed = std::make_shared<std::atomic<int>>(0);
        const auto openReceiver = [&] {
            auto request = std::make_shared<ubersdr::ReceiverSession>(server.url(), "", true, 20);
            primaryWorker.submit([request, completed] { request->run(); ++*completed; });
            return request;
        };
        auto first = openReceiver();
        auto stalled = server.accept();
        expect(stalled.contains("POST /connection "), "Play skipped admission");
        const auto start = Clock::now();
        first->cancel();
        auto receiver = openReceiver();
        expect(Clock::now() - start < 250ms, "cancel and replacement waited for the stalled admission");
        expect(!first->admission() && receiver->endpoint().sessionId != first->endpoint().sessionId,
               "the replacement reused a cancelled admission");

        server.accept().admit();
        expect(waitFor([&] { return receiver->admission() != nullptr; }), "admission was never published");
        expect(receiver->admission()->iqModes.size() == 2, "the advertised modes were lost");
        auto output = std::make_shared<ubersdr::IqOutput>(8192);
        const auto openPrimary = [&](const char* mode, int rate) {
            auto feed = std::make_shared<ubersdr::IqStream>(receiver->endpoint(), output, mode, 7100000, rate, 0, 0.0);
            receiver->replacePrimary(feed);
            return feed;
        };
        auto primary = openPrimary("iq48", 48000);
        auto iq = server.accept();
        auto spectrum = server.accept();
        if (iq.contains("/ws/user-spectrum")) { std::swap(iq, spectrum); }
        expect(iq.contains("mode=iq48") && spectrum.contains("/ws/user-spectrum"), "unexpected primary and spectrum paths");
        expect(iq.contains(receiver->endpoint().sessionId) && spectrum.contains(receiver->endpoint().sessionId),
               "the spectrum did not use the admitted session ID");
        expect(iq.contains("min_margin=20") && !spectrum.contains("min_margin"), "the IQ quality did not reach the primary only");
        iq.upgrade();
        spectrum.upgrade();
        expect(waitFor([&] { return primary->connected() && receiver->spectrumConnected(); }), "WebSocket upgrade failed");
        expect(primary->sampleRate() == 0 && primary->firstIqTimedOut(Clock::now() + 13s),
               "a WebSocket upgrade was reported as IQ");
        iq.sendIq(48000);
        expect(waitFor([&] { return primary->sampleRate() == 48000; }), "first primary block was never decoded");
        expect(output->read_for(50ms) == 0, "IQ entered the graph before the owner applied its rate");
        primary->activate();
        expect(output->read_for(1s) == 224, "primary IQ did not reach its DSP stream");
        output->flush();

        auto secondaryOutput = std::make_shared<ubersdr::IqOutput>(4096);
        auto secondary = std::make_shared<ubersdr::IqStream>(receiver->endpoint(), secondaryOutput, "iq", 7130000, 12000, 0, 30000, 1, "test");
        secondaryWorker.submit([secondary, completed] { secondary->runSecondary(); ++*completed; });
        auto vfo = server.accept();
        expect(vfo.contains("vfo=1") && vfo.contains(receiver->endpoint().sessionId), "the secondary used the wrong session");
        expect(vfo.contains("min_margin=20"), "the IQ quality did not reach the secondary");
        vfo.upgrade();
        vfo.sendIq(12000);
        expect(waitFor([&] { return secondary->sampleRate() == 12000; }), "first secondary block was never decoded");
        secondary->activate();

        // Leave the primary DSP reader backpressured during a width change.
        for (int i = 0; i < 8; ++i) { iq.sendIq(48000); }
        primary->retire();
        auto wider = openPrimary("iq96", 96000);
        auto next = server.accept();
        expect(next.contains("mode=iq96") && next.contains(receiver->endpoint().sessionId), "width change opened a different receiver");
        next.upgrade();
        next.sendIq(96000);
        expect(waitFor([&] { return wider->sampleRate() == 96000; }), "width change did not admit replacement IQ");
        wider->activate();
        expect(receiver->spectrumConnected() && secondary->connected(), "a primary width change closed another socket");
        next.peer->close();
        expect(waitFor([&] { return wider->failure() != nullptr; }), "primary close did not report failure");

        secondary->retire();
        wider->retire();
        receiver->cancel();
        expect(waitFor([&] { return *completed == 3; }), "cancel left a worker blocked by an unread DSP stream");
    }

    void testLosslessRequest() {
        Listener server;
        ubersdr::UberSDRClient client(ubersdr::UberSDRClient::newSessionId());
        client.start(server.url(), "iq48", 7100000);
        const auto request = server.accept();
        expect(request.contains("mode=iq48") && !request.contains("min_margin"), "a lossless stream asked for reduced depth");
        request.peer->close();
        client.stop();
    }
}

int main() {
    return test_support::run("UberSDR session", [] { testSession(); testLosslessRequest(); });
}
