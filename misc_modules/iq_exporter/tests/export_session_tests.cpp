#include "export_session.h"
#include "test_support.h"

#include <utils/net.h>
#include <utils/session_worker.h>

#include <array>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

using iq_exporter::ExportSession;

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Status = ExportSession::Status;
    using test_support::expect;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return ready();
    }

    struct LocalPort {
        LocalPort() {
            for (; port < 24490; ++port) {
                try { listener = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve an IQ export loopback port");
        }

        std::shared_ptr<net::Socket> accept() const {
            auto peer = listener->accept(nullptr, 2000);
            expect(peer != nullptr, "exporter did not reach the TCP fixture");
            return peer;
        }

        int port = 24450;
        std::shared_ptr<net::Listener> listener;
    };

    class Exporter {
    public:
        ~Exporter() { stop(); }

        std::shared_ptr<ExportSession> start(ExportSession::Settings settings) {
            stop();
            auto next = std::make_shared<ExportSession>(std::move(settings));
            worker.submit([next] { next->run(); });
            current = next;
            return next;
        }

        void stop() {
            if (auto old = std::exchange(current, {})) { old->cancel(); }
        }

    private:
        SessionWorker worker;
        std::shared_ptr<ExportSession> current;
    };

    void expectStatus(ExportSession& session, Status want, const char* message) {
        expect(waitFor([&] { return session.status() == want || session.status() == Status::Failed; }), message);
        if (session.status() == Status::Failed && want != Status::Failed) {
            throw std::runtime_error(session.error());
        }
        expect(session.status() == want, message);
    }

    bool closed(net::Socket& socket) {
        uint8_t byte;
        return waitFor([&] {
            socket.recv(&byte, sizeof(byte), false, 25);
            return !socket.isOpen();
        });
    }

    void appendSamples(ExportSession& session, int groups, int count, float& next) {
        std::vector<dsp::complex_t> block(count);
        for (int i = 0; i < groups; ++i) {
            for (auto& s : block) { s = {next, -next}; ++next; }
            session.consume(block.data(), count);
        }
    }

    void checkWholePackets(const std::vector<uint8_t>& data, int packetSize) {
        expect(!data.empty() && data.size() % packetSize == 0, "backpressure left a partial packet");
        for (size_t offset = 0; offset < data.size(); offset += packetSize) {
            float previous = 0;
            for (int i = 0; i < packetSize / sizeof(dsp::complex_t); ++i) {
                dsp::complex_t sample;
                std::memcpy(&sample, data.data() + offset + i * sizeof(sample), sizeof(sample));
                expect(sample.im == -sample.re, "a TCP packet was misaligned");
                expect(i == 0 || sample.re == previous + 1, "a TCP packet crossed an input gap");
                previous = sample.re;
            }
        }
    }

    void backpressureKeepsPacketsWhole() {
        LocalPort endpoint;
        Exporter exporter;
        constexpr int packetSize = 32768;
        auto session = exporter.start({"127.0.0.1", endpoint.port, PROTOCOL_TCP_CLIENT, SAMPLE_TYPE_FLOAT32, packetSize});
        auto receiver = endpoint.accept();
        expectStatus(*session, Status::Connected, "TCP client did not connect");

        // Use a partial packet before forcing the handoff to drop samples.
        // The next accepted block after a gap must start a fresh packet.
        float next = 0;
        appendSamples(*session, 1, 9, next);
        appendSamples(*session, 90, 65536, next);
        expect(session->droppedSamples() != 0, "producer did not exercise the bounded queue");

        std::vector<uint8_t> received;
        auto readUntilQuiet = [&] {
            std::array<uint8_t, 3000> bytes;
            for (auto deadline = Clock::now() + 4s; Clock::now() < deadline;) {
                const int count = receiver->recv(bytes.data(), bytes.size(), false, 250);
                if (count <= 0) { return; }
                received.insert(received.end(), bytes.data(), bytes.data() + count);
            }
            throw std::runtime_error("fixture failed to drain after backpressure");
        };
        readUntilQuiet();
        appendSamples(*session, 1, 8192, next);
        readUntilQuiet();
        checkWholePackets(received, packetSize);

        // No samples are submitted while the receiver closes. The network
        // worker must detect EOF even when the DSP graph is idle.
        receiver->close();
        expectStatus(*session, Status::Closed, "an idle TCP client did not detect EOF");
    }

    // A HackRF transfer is 131,072 samples. The whole block must reach an
    // idle reader even though it is larger than any packet.
    void largeBlockIsNotTruncated() {
        LocalPort endpoint;
        Exporter exporter;
        constexpr int packetSize = 32768;
        constexpr int blockSamples = 131072;
        auto session = exporter.start({"127.0.0.1", endpoint.port, PROTOCOL_TCP_CLIENT, SAMPLE_TYPE_FLOAT32, packetSize});
        auto receiver = endpoint.accept();
        expectStatus(*session, Status::Connected, "TCP client did not connect");

        float next = 0;
        appendSamples(*session, 1, blockSamples, next);
        expect(session->droppedSamples() == 0, "a large input block was truncated");

        const size_t expected = size_t(blockSamples) * sizeof(dsp::complex_t);
        std::vector<uint8_t> received;
        std::array<uint8_t, 65536> bytes;
        for (auto deadline = Clock::now() + 4s; received.size() < expected && Clock::now() < deadline;) {
            const int count = receiver->recv(bytes.data(), bytes.size(), false, 250);
            if (count > 0) { received.insert(received.end(), bytes.data(), bytes.data() + count); }
        }
        expect(received.size() == expected, "the large block did not arrive whole");
        checkWholePackets(received, packetSize);
        expect(session->droppedSamples() == 0, "the large block lost samples on the wire");
    }

    void expectInt16Packet(net::Socket& peer, int16_t value) {
        std::array<int16_t, 8> data{};
        const int bytes = sizeof(data);
        expect(peer.recv(reinterpret_cast<uint8_t*>(data.data()), bytes, true, 1000) == bytes, "missing Int16 IQ packet");
        for (size_t i = 0; i < data.size(); i += 2) {
            expect(data[i] == value && data[i + 1] == -value, "packet contained stale or incorrect samples");
        }
    }

    void listenerReplacementAndIndependentUdp() {
        LocalPort endpoint;
        auto rxUdp = net::openudp(net::Address(net::IP_t{0}, 0), net::Address("127.0.0.1", endpoint.port));
        endpoint.listener.reset();
        Exporter listener;
        Exporter udp;
        const ExportSession::Settings serverSettings{"127.0.0.1", endpoint.port, PROTOCOL_TCP_SERVER, SAMPLE_TYPE_INT16, 16};
        auto server = listener.start(serverSettings);
        auto datagrams = udp.start({"127.0.0.1", endpoint.port, PROTOCOL_UDP, SAMPLE_TYPE_INT16, 16});
        expectStatus(*server, Status::Listening, "TCP server did not listen");
        expectStatus(*datagrams, Status::Sending, "independent UDP exporter did not start");

        auto first = net::connect("127.0.0.1", endpoint.port, 1000);
        expectStatus(*server, Status::Connected, "first listener peer did not connect");
        const dsp::complex_t prefix[] = {{0.25f, -0.25f}, {0.25f, -0.25f}};
        server->consume(prefix, 2);

        auto second = net::connect("127.0.0.1", endpoint.port, 1000);
        expect(closed(*first), "a replaced TCP peer stayed open");
        const dsp::complex_t samples[] = {{0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, -0.5f}};
        // Wait for the new feed to be published. Then one complete packet
        // must contain only the new peer's samples.
        for (int i = 0; i < 3; ++i) {
            server->consume(samples, 4);
            std::this_thread::sleep_for(10ms);
        }
        expectInt16Packet(*second, 16384);
        datagrams->consume(samples, 4);
        expectInt16Packet(*rxUdp, 16384);

        second->close();
        expectStatus(*server, Status::Listening, "listener did not return to accepting after EOF");
        listener.stop();
        auto replacement = listener.start(serverSettings);
        expectStatus(*replacement, Status::Listening, "same-port restart raced the old listener's close");
        datagrams->consume(samples, 4);
        expectInt16Packet(*rxUdp, 16384);
    }

    void latestJobAndFailure() {
        auto data = std::make_shared<std::array<std::atomic<bool>, 5>>();
        for (auto& value : *data) { value = false; }
        SessionWorker busy;
        SessionWorker independent;
        busy.submit([data] {
            (*data)[0] = true;
            waitFor([&] { return (*data)[1].load(); }, 4s);
        });
        expect(waitFor([&] { return (*data)[0].load(); }), "serial worker did not enter the blocked job");
        busy.submit([data] { (*data)[2] = true; });
        busy.submit([data] { (*data)[3] = true; });
        independent.submit([data] { (*data)[4] = true; });
        expect(waitFor([&] { return (*data)[4].load(); }) && !(*data)[3], "an independent worker waited for a blocked job");
        (*data)[1] = true;
        expect(waitFor([&] { return (*data)[3].load(); }) && !(*data)[2], "superseded job ran on the worker");

        LocalPort occupied;
        Exporter exporter;
        auto failed = exporter.start({"127.0.0.1", occupied.port, PROTOCOL_TCP_SERVER, SAMPLE_TYPE_INT16, 1024});
        expectStatus(*failed, Status::Failed, "bind failure did not reach the owner");
        expect(!failed->error().empty(), "bind failure omitted the reason");

        occupied.listener.reset();
        auto refused = exporter.start({"127.0.0.1", occupied.port, PROTOCOL_TCP_CLIENT, SAMPLE_TYPE_INT16, 1024});
        expect(waitFor([&] { return refused->status() == Status::Failed; }, 6s)
               && !refused->error().empty(), "connection refusal did not reach the owner");
    }
}

int main() {
    return test_support::run("iq_exporter_session_tests", [] {
        backpressureKeepsPacketsWhole();
        largeBlockIsNotTruncated();
        listenerReplacementAndIndependentUdp();
        latestJobAndFailure();
    });
}
