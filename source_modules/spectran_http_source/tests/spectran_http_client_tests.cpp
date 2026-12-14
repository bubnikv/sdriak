#include "spectran_http_client.h"
#include "test_support.h"

#include <utils/net.h>

#include <array>
#include <chrono>
#include <sstream>

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        for (;;) {
            if (ready()) { return true; }
            if (Clock::now() >= deadline) { return false; }
            std::this_thread::sleep_for(2ms);
        }
    }

    struct Listener {
        Listener() {
            for (; port < 24820; ++port) {
                try { socket = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve a Spectran loopback port");
        }

        std::shared_ptr<net::Socket> accept() {
            auto peer = socket->accept(nullptr, 2000);
            expect(peer != nullptr, "Spectran did not reach the loopback listener");
            return peer;
        }

        uint16_t port = 24800;
        std::shared_ptr<net::Listener> socket;
    };

    void write(net::Socket& socket, const std::string& data) {
        const auto deadline = Clock::now() + 2s;
        for (size_t offset = 0; offset < data.size();) {
            const auto* buffer = reinterpret_cast<const uint8_t*>(data.data() + offset);
            const int count = socket.send(buffer, data.size() - offset);
            expect(socket.isOpen() && Clock::now() < deadline, "fixture send did not finish");
            if (count > 0) { offset += count; }
            else { std::this_thread::sleep_for(2ms); }
        }
    }

    std::string readRequest(net::Socket& socket, const std::string& path) {
        std::string request;
        std::array<uint8_t, 4096> data;
        const auto deadline = Clock::now() + 2s;
        size_t length = 0;
        do {
            const int count = socket.recv(data.data(), data.size(), false, 25);
            expect(socket.isOpen() && Clock::now() < deadline, "Spectran request did not finish");
            if (count > 0) { request.append(reinterpret_cast<const char*>(data.data()), count); }
            const auto end = request.find("\r\n\r\n");
            if (end != std::string::npos) {
                length = end + 4;
                const auto body = request.find("Content-Length: ");
                if (body != std::string::npos) { length += std::stoull(request.substr(body + 16)); }
            }
        } while (length == 0 || request.size() < length);
        expect(request.rfind(path, 0) == 0, "unexpected Spectran HTTP method or path");
        return request;
    }

    bool disconnected(net::Socket& socket) {
        uint8_t data;
        return waitFor([&] {
            socket.recv(&data, 1, false, 25);
            return !socket.isOpen();
        });
    }

    std::string metadata(uint64_t center, uint64_t rate) {
        return "{\"startFrequency\" : " + std::to_string(center - rate / 2)
            + ",\"endFrequency\":" + std::to_string(center + rate / 2)
            + ",\"sampleFrequency\":" + std::to_string(rate) + ".0}\r\n\x1E";
    }

    std::string chunk(uint64_t center, uint64_t rate, float sample) {
        std::string body = metadata(center, rate);
        const dsp::complex_t iq[] = {{sample, -sample}, {sample, -sample},
                                     {sample, -sample}, {sample, -sample},
                                     {sample, -sample}, {sample, -sample},
                                     {sample, -sample}, {sample, -sample}};
        body.append(reinterpret_cast<const char*>(iq), sizeof(iq));
        std::ostringstream frame;
        frame << std::hex << body.size() << ";from=fixture\r\n" << body << "\r\n";
        return frame.str();
    }

    constexpr auto startGet = "GET /stream?format=float32 HTTP/";
    constexpr auto tunePut = "PUT /remoteconfig HTTP/";
    constexpr auto okStream = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";

    SpectranHTTPClient& ready(SpectranHTTPClient::Session& session) {
        expect(waitFor([&] { return session.client() != nullptr || session.error() != nullptr; }), "stream was not admitted");
        if (session.error()) { throw std::runtime_error(*session.error()); }
        return *session.client();
    }

    SpectranHTTPClient::Metadata readReport(SpectranHTTPClient& client, uint64_t since) {
        std::optional<SpectranHTTPClient::Metadata> value;
        expect(waitFor([&] { value = client.metadataAfter(since); return value.has_value(); }), "missing metadata report");
        return *value;
    }

    void expectTune(net::Socket& peer, uint64_t frequency, uint64_t rate) {
        const auto data = readRequest(peer, tunePut);
        expect(data.find("\"centerfreq\":" + std::to_string(frequency) + ",") != std::string::npos
               && data.find("\"samplerate\":" + std::to_string(rate) + ",") != std::string::npos
               && data.find("\"spanfreq\":" + std::to_string(rate) + "}") != std::string::npos,
               "tune did not carry the latest target and reported sample rate");
    }

    void streamingAndControl() {
        Listener listener;
        auto output = std::make_shared<SpectranHTTPClient::Stream>(4);
        auto obsolete = SpectranHTTPClient::openSession("localhost", listener.port, output);
        auto oldPeer = listener.accept();
        readRequest(*oldPeer, startGet);
        write(*oldPeer, "HTTP/1.1 200 OK\r\nTransfer-Enc");
        expect(!obsolete->client(), "partial HTTP header admitted the stream");
        obsolete.reset();

        auto session = SpectranHTTPClient::openSession("127.0.0.1", listener.port, output);
        auto peer = listener.accept();
        expect(disconnected(*oldPeer), "cancelled HTTP handshake left the prior connection open");
        readRequest(*peer, startGet);
        write(*peer, std::string(okStream) + chunk(7100000, 300000, 0.25f));
        auto& client = ready(*session);
        auto idle = readReport(client, 0);
        expect(idle.sampleRate == 300000 && idle.centerFrequency == 7100000, "lost metadata buffered with the HTTP header");
        expect(output->read_for(50ms) == 0, "idle stream published IQ");

        const auto first = client.start();
        write(*peer, chunk(7200000, 400000, 0.5f));
        const auto active = readReport(client, idle.revision);
        expect(active.sampleRate == 400000 && active.centerFrequency == 7200000, "frequency and rate were not paired");
        client.acknowledgeMetadata(idle.revision);
        expect(output->read_for(50ms) == 0 && !client.receivedIq(first), "IQ arrived before this report was applied");
        client.acknowledgeMetadata(active.revision);
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == 0.5f,
               "IQ after acknowledgement was not decoded or split at capacity");
        expect(waitFor([&] { return client.receivedIq(first); }), "first swap did not confirm Play");
        client.stop();
        output->flush();

        const auto second = client.start();
        expect(second != first && !client.receivedIq(second), "stale IQ confirmed the new Play");
        write(*peer, chunk(7200000, 400000, -0.5f));
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == -0.5f, "Stop did not retire a blocked producer");
        output->flush();
        expect(output->read_for(1s) == 4, "second block of IQ was lost");
        output->flush();

        client.setCenterFrequency(7300000);
        auto stalled = listener.accept();
        expectTune(*stalled, 7300000, 400000);
        client.setCenterFrequency(7400000);
        client.setCenterFrequency(7200000); // Back to the reported center while an earlier PUT is in flight.
        write(*peer, chunk(7200000, 400000, 0.75f));
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == 0.75f, "stalled PUT starved the IQ worker");
        output->flush();
        expect(output->read_for(1s) == 4, "stalled PUT lost the second IQ block");
        output->flush();
        expect(!listener.socket->accept(nullptr, 50), "tunes overlapped on the wire");
        write(*stalled, "HTTP/1.1 204 No Content\r\n\r\n");

        auto latest = listener.accept();
        expectTune(*latest, 7200000, 400000);
        write(*latest, "HTTP/1.1 503 Unavailable\r\nContent-Length: 0\r\n\r\n");
        std::optional<std::string> outcome;
        expect(waitFor([&] { outcome = client.takeTuneError(); return outcome.has_value(); }), "missing tune outcome");
        expect(outcome->find("503") != std::string::npos, "tune outcome omitted the HTTP status");
        expect(!client.streamError(), "tune failure retired the IQ stream");

        // Leave a control reply outstanding and the stream mid-chunk at the
        // same time. Both operations must release their sockets on retirement.
        client.setCenterFrequency(7200000);
        auto pending = listener.accept();
        expectTune(*pending, 7200000, 400000);
        write(*peer, "1000\r\n" + metadata(7250000, 500000));
        const auto partial = readReport(client, active.revision);
        expect(partial.centerFrequency == 7250000, "could not reach the mid-chunk cancellation case");
        session.reset();
        auto replacement = SpectranHTTPClient::openSession("127.0.0.1", listener.port, output);
        auto newPeer = listener.accept();
        expect(disconnected(*peer) && disconnected(*pending), "a cancelled session kept its stream or PUT socket open");
        readRequest(*newPeer, startGet);
        write(*newPeer, okStream);
        auto& newClient = ready(*replacement);
        write(*newPeer, "0\r\n\r\n");
        expect(waitFor([&] { return newClient.streamError().has_value(); }), "stream termination never reached the owner");
    }

    void unsuccessfulHandshake() {
        Listener listener;
        auto session = SpectranHTTPClient::openSession("127.0.0.1", listener.port, std::make_shared<SpectranHTTPClient::Stream>(4));
        auto peer = listener.accept();
        readRequest(*peer, startGet);
        write(*peer, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        expect(waitFor([&] { return session->error() != nullptr; })
               && session->error()->find("404") != std::string::npos && !session->client(), "HTTP failure admitted a stream");
    }

    void startupWaitsForTunedIq() {
        Listener listener;
        auto output = std::make_shared<SpectranHTTPClient::Stream>(8);
        auto session = SpectranHTTPClient::openSession("127.0.0.1", listener.port, output);
        auto peer = listener.accept();
        readRequest(*peer, startGet);
        write(*peer, okStream);
        auto& client = ready(*session);
        const auto run = client.start(7200000);

        write(*peer, chunk(7100000, 48000, 0.25f));
        const auto oldReport = readReport(client, 0);
        client.acknowledgeMetadata(oldReport.revision);
        auto firstTune = listener.accept();
        expectTune(*firstTune, 7200000, 48000);
        expect(output->read_for(50ms) == 0 && !client.receivedIq(run), "pending startup tune leaked old-center IQ");

        // The user can change the target while Play is waiting on the first tune.
        client.setCenterFrequency(7300000);
        write(*firstTune, "HTTP/1.1 204 No Content\r\n\r\n");
        auto nextTune = listener.accept();
        expectTune(*nextTune, 7300000, 48000);
        write(*peer, chunk(7200000, 48000, 0.5f));
        const auto firstReport = readReport(client, oldReport.revision);
        client.acknowledgeMetadata(firstReport.revision);
        expect(output->read_for(50ms) == 0 && !client.receivedIq(run), "superseded center confirmed Play");

        write(*peer, chunk(7300000, 96000, 0.75f));
        const auto tuned = readReport(client, firstReport.revision);
        expect(tuned.centerFrequency == 7300000 && tuned.sampleRate == 96000, "wrong report for the latest tune");
        write(*nextTune, "HTTP/1.1 204 No Content\r\n\r\n");
        expect(output->read_for(50ms) == 0 && !client.receivedIq(run), "tuned IQ arrived before its rate was applied");
        client.acknowledgeMetadata(tuned.revision);
        expect(output->read_for(1s) == 8 && output->readBuf[0].re == 0.75f, "the latest tune did not release IQ");
        expect(waitFor([&] { return client.receivedIq(run); }), "tuned IQ did not confirm Play");
    }

    void rejectedStartupTuneFailsPlay() {
        Listener listener;
        auto output = std::make_shared<SpectranHTTPClient::Stream>(8);
        auto session = SpectranHTTPClient::openSession("127.0.0.1", listener.port, output);
        auto peer = listener.accept();
        readRequest(*peer, startGet);
        write(*peer, okStream);
        auto& client = ready(*session);
        const auto run = client.start(7200000);

        write(*peer, chunk(7100000, 48000, 0.25f));
        client.acknowledgeMetadata(readReport(client, 0).revision);
        auto rejected = listener.accept();
        expectTune(*rejected, 7200000, 48000);
        write(*rejected, "HTTP/1.1 503 Unavailable\r\nContent-Length: 0\r\n\r\n");
        expect(waitFor([&] { return client.streamError().has_value(); }) &&
               client.streamError()->find("503") != std::string::npos, "a rejected startup tune did not fail Play");

        write(*peer, chunk(7200000, 48000, 0.5f));
        client.acknowledgeMetadata(readReport(client, 1).revision);
        expect(output->read_for(50ms) == 0 && !client.receivedIq(run), "a failed startup tune leaked IQ");
    }
}

int main() {
    return test_support::run("spectran_http_client_tests", [] {
        streamingAndControl();
        unsuccessfulHandshake();
        startupWaitsForTunedIq();
        rejectedStartupTuneFailsPlay();
    });
}
