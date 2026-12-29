#include "rfspace_client.h"
#include "test_support.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    template<class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return ready();
    }

    struct Listener {
        Listener() {
            for (; port < 24780; ++port) {
                try { socket = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve an RFSpace loopback port");
        }

        std::shared_ptr<net::Socket> accept() {
            auto peer = socket->accept(nullptr, 2000);
            expect(peer != nullptr, "RFSpace session did not reach the listener");
            return peer;
        }

        uint16_t port = 24760;
        std::shared_ptr<net::Listener> socket;
    };

    void write(net::Socket& socket, const uint8_t* data, size_t size) {
        const auto deadline = Clock::now() + 2s;
        for (size_t offset = 0; offset < size;) {
            const int sent = socket.send(data + offset, size - offset);
            expect(socket.isOpen() && Clock::now() < deadline, "fixture write did not finish");
            if (sent > 0) { offset += sent; }
            else { std::this_thread::sleep_for(2ms); }
        }
    }

    void read(net::Socket& socket, uint8_t* data, size_t size) {
        const auto deadline = Clock::now() + 2s;
        for (size_t offset = 0; offset < size;) {
            const int received = socket.recv(data + offset, size - offset, false, 25);
            expect(socket.isOpen() && Clock::now() < deadline, "fixture read did not finish");
            if (received > 0) { offset += received; }
        }
    }

    void expectCommand(net::Socket& peer, const std::vector<uint8_t>& expected) {
        for (;;) {
            std::array<uint8_t, 2> header{};
            read(peer, header.data(), header.size());
            const size_t size = header[0] | (size_t(header[1] & 0x1F) << 8);
            expect(size >= 4 && size <= 10, "invalid command length");
            std::vector<uint8_t> packet(size);
            std::copy(header.begin(), header.end(), packet.begin());
            read(peer, packet.data() + 2, size - 2);
            // Idle heartbeat can arrive between settings.
            if (packet == std::vector<uint8_t>{4, 0x20, 0x18, 0}) { continue; }
            expect(packet == expected, "unexpected RFSpace command bytes or ordering");
            return;
        }
    }

    constexpr uint8_t productId[] = {8, 0, 9, 0, 'C', 'L', 'I', 'Q'};
    const std::vector<uint8_t> identify = {4, 0x20, 9, 0};
    const std::vector<uint8_t> stop = {8, 0, 0x18, 0, 0, 1, 0, 0};
    const std::vector<uint8_t> start = {8, 0, 0x18, 0, 0x80, 2, 0, 0};

    void sendIq(net::Socket& udp, int16_t i, uint16_t sequence = 0) {
        std::array<uint8_t, 36> packet{36, 0x80, uint8_t(sequence), uint8_t(sequence >> 8)};
        for (size_t offset = 4; offset < packet.size(); offset += 4) {
            packet[offset] = uint8_t(i);
            packet[offset + 1] = uint8_t(uint16_t(i) >> 8);
            packet[offset + 3] = 0xC0;
        }
        expect(udp.send(packet.data(), packet.size()) == packet.size(), "could not send fixture IQ");
    }

    void cancelAndRestartPlayback() {
        Listener listener;
        auto output = std::make_shared<rfspace::Client::Stream>(4);
        auto cancelled = rfspace::Client::openSession("localhost", listener.port, output);
        auto oldPeer = listener.accept();
        expectCommand(*oldPeer, identify);
        write(*oldPeer, productId, 1);
        expect(!cancelled->client(), "partial device identification admitted a client");
        cancelled.reset();

        auto session = rfspace::Client::openSession("127.0.0.1", listener.port, output);
        auto peer = listener.accept();
        uint8_t unexpected;
        expect(waitFor([&] {
            expect(oldPeer->recv(&unexpected, 1, false, 25) <= 0, "cancelled receiver was configured");
            return !oldPeer->isOpen();
        }), "identification cancellation left the old TCP socket open");

        expectCommand(*peer, identify);
        write(*peer, productId, 3);
        expect(!session->client(), "partial product ID admitted a client");
        write(*peer, productId + 3, sizeof(productId) - 3);
        expectCommand(*peer, stop);
        expect(waitFor([&] { return session->client() != nullptr; }), "valid product ID did not admit the receiver");
        auto& client = *session->client();
        expect(client.deviceId() == rfspace::RFSPACE_DEV_ID_CLOUD_IQ && client.getSamplerates().front() == 1228800,
               "receiver model did not choose the correct sample rates");

        client.setSampleRate(614400);
        client.setFrequency(0x0102030405);
        client.setGain(-20);
        client.setPort(rfspace::RFSPACE_RF_PORT_2);
        expectCommand(*peer, {9, 0, 0xB8, 0, 0, 0, 0x60, 0x09, 0});
        expectCommand(*peer, {10, 0, 0x20, 0, 0, 5, 4, 3, 2, 1});
        expectCommand(*peer, {6, 0, 0x38, 0, 0, 0xEC});
        expectCommand(*peer, {6, 0, 0x30, 0, 0, 2});

        auto udp = net::openudp("127.0.0.1", listener.port, "127.0.0.1", 0);
        sendIq(*udp, 0);
        expect(output->read_for(75ms) == 0, "idle receiver published IQ");
        const auto first = client.start();
        expectCommand(*peer, start);
        expect(!client.receivedIq(first), "start was accepted before IQ");
        sendIq(*udp, 16384);
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == 0.5f && output->readBuf[0].im == -0.5f,
               "first packet was not decoded or split into capacity-sized blocks");
        expect(waitFor([&] { return client.receivedIq(first); }), "first publish did not confirm the run");

        // Leave the DSP consumer holding a block while the producer tries to
        // swap its next block. Stop must wake that producer without joining.
        client.stop();
        expectCommand(*peer, stop);
        output->flush();
        const auto next = client.start();
        expectCommand(*peer, start);
        expect(next != first && !client.receivedIq(next), "previous IQ confirmed the replacement run");
        // A late packet from the stopped capture arrives after the restart.
        sendIq(*udp, 8192, 7);
        expect(output->read_for(75ms) == 0 && !client.receivedIq(next),
               "a packet from the stopped capture was published or confirmed the replacement run");
        sendIq(*udp, -16384);
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == -0.5f,
               "replacement run retained samples from the stopped run");
        expect(waitFor([&] { return client.receivedIq(next); }), "replacement IQ was not confirmed");
        output->flush();
        // Take the packet's second block so none is left for the next run.
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == -0.5f, "second block of the packet was lost");
        output->flush();

        // A receiver that does not restart its numbering still streams.
        client.stop();
        expectCommand(*peer, stop);
        const auto third = client.start();
        expectCommand(*peer, start);
        sendIq(*udp, 8192, 40);
        expect(output->read_for(75ms) == 0, "a mid-sequence packet was accepted before the capture start wait");
        std::this_thread::sleep_for(300ms);
        sendIq(*udp, 8192, 41);
        expect(output->read_for(1s) == 4 && output->readBuf[0].re == 0.25f,
               "a receiver without a sequence restart never streamed");
        expect(waitFor([&] { return client.receivedIq(third); }), "IQ without a sequence restart was not confirmed");
        output->flush();

        peer->close();
        expect(waitFor([&] { return client.failureReason() != nullptr; }), "TCP EOF left the UDP source apparently connected");
    }

    void connectionFailures() {
        Listener listener;
        auto output = std::make_shared<rfspace::Client::Stream>(4);
        auto silent = rfspace::Client::openSession("127.0.0.1", listener.port, output);
        auto silentPeer = listener.accept();
        expectCommand(*silentPeer, identify);
        expect(waitFor([&] { return silent->error() != nullptr; }, 4s)
               && silent->error()->find("identify") != std::string::npos && !silent->client(),
               "a silent receiver did not fail identification");
        silent.reset();

        auto invalid = rfspace::Client::openSession("127.0.0.1", listener.port, output);
        auto badPeer = listener.accept();
        expectCommand(*badPeer, identify);
        const uint8_t invalidLength[] = {1, 0};
        write(*badPeer, invalidLength, sizeof(invalidLength));
        expect(waitFor([&] { return invalid->error() != nullptr; }) && !invalid->client(),
               "malformed control header admitted a receiver");
        invalid.reset();

        listener.socket.reset();
        auto refused = rfspace::Client::openSession("127.0.0.1", listener.port, output);
        expect(waitFor([&] { return refused->error() != nullptr; }, 5s) && !refused->client(),
               "connection refusal did not reach the control owner");
    }
}

int main() {
    return test_support::run("rfspace_client_tests", [] {
        cancelAndRestartPlayback();
        connectionFailures();
    });
}
