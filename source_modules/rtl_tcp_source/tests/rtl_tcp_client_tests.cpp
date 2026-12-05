#include "rtl_tcp_client.h"
#include "test_support.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <utility>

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
            for (; port < 24720; ++port) {
                try { socket = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve a loopback RTL-TCP port");
        }

        std::shared_ptr<net::Socket> accept() {
            auto peer = socket->accept(nullptr, 2000);
            expect(peer != nullptr, "connection worker did not reach the fixture");
            return peer;
        }

        uint16_t port = 24700;
        std::shared_ptr<net::Listener> socket;
    };

    void write(net::Socket& peer, const uint8_t* data, size_t length) {
        const auto deadline = Clock::now() + 2s;
        for (size_t offset = 0; offset < length;) {
            const int count = peer.send(data + offset, length - offset);
            expect(peer.isOpen() && Clock::now() < deadline, "test peer could not send data");
            if (count <= 0) { std::this_thread::sleep_for(2ms); continue; }
            offset += count;
        }
    }

    std::pair<uint8_t, uint32_t> readCommand(net::Socket& peer) {
        std::array<uint8_t, 5> command{};
        const auto deadline = Clock::now() + 2s;
        for (size_t offset = 0; offset < command.size();) {
            const int count = peer.recv(command.data() + offset, command.size() - offset, false, 25);
            expect(peer.isOpen() && Clock::now() < deadline, "RTL-TCP command did not reach the peer");
            if (count > 0) { offset += count; }
        }
        uint32_t value;
        std::memcpy(&value, command.data() + 1, sizeof(value));
        return {command[0], ntohl(value)};
    }

    constexpr uint8_t greeting[] = {'R', 'T', 'L', '0', 0, 0, 0, 5, 0, 0, 0, 29};

    void checkBlockedConnection() {
        struct Gate {
            std::atomic<bool> started{false};
            std::atomic<bool> release{false};
            std::atomic<bool> finished{false};
        };
        auto gate = std::make_shared<Gate>();
        auto stalled = rtltcp::Session::open([gate](const auto&) -> std::unique_ptr<rtltcp::Client> {
            gate->started = true;
            // Model a socket connect that cannot observe cancellation until
            // the operating system returns.
            waitFor([&] { return gate->release.load(); }, 5s);
            gate->finished = true;
            return nullptr;
        });
        expect(waitFor([&] { return gate->started.load(); }) && !gate->finished, "open waited for the dial");
        stalled.reset();
        expect(!gate->finished, "cancel waited for the dial");

        Listener listener;
        auto output = std::make_shared<rtltcp::Client::Stream>(16);
        auto latest = rtltcp::openSession("127.0.0.1", listener.port, output);
        expect(!latest->client() && !gate->finished, "retry waited for the stale dial");
        gate->release = true;
        auto peer = listener.accept();
        write(*peer, greeting, sizeof(greeting));
        expect(waitFor([&] { return latest->client() != nullptr; }), "stalled dial lost the replacement");
    }

    void checkPlaybackAndReplacement() {
        Listener listener;
        auto output = std::make_shared<rtltcp::Client::Stream>(16);
        auto notifications = std::make_shared<std::atomic<int>>(0);
        auto obsolete = rtltcp::openSession("127.0.0.1", listener.port, output);
        auto oldPeer = listener.accept();
        write(*oldPeer, greeting, 5);
        expect(obsolete->client() == nullptr, "partial greeting admitted a client");
        obsolete.reset();

        auto status = std::make_shared<rtltcp::GreetingStatus>();
        auto session = rtltcp::openSession("127.0.0.1", listener.port, output,
                                           [notifications] { ++*notifications; }, false, status);
        auto peer = listener.accept();
        uint8_t data[5];
        expect(waitFor([&] {
            const int count = oldPeer->recv(data, sizeof(data), false, 25);
            expect(count <= 0, "cancelled greeting sent commands");
            return !oldPeer->isOpen();
        }), "cancelled greeting kept the prior socket open");
        write(*peer, greeting, 4);
        expect(output->read_for(40ms) == 0 && !session->client(), "magic alone completed the greeting");
        write(*peer, greeting + 4, sizeof(greeting) - 4);
        expect(waitFor([&] { return session->client() != nullptr; }), "valid greeting did not admit the device");
        expect(!status->retryRawIq, "valid greeting offered a Raw IQ retry");

        auto* client = session->client();
        client->start({7100000, 250000, -15, 2, 4, true, false, true, true});
        const std::pair<uint8_t, uint32_t> setup[] = {
            {1, 7100000}, {2, 250000}, {5, uint32_t(-15)}, {9, 2}, {8, 1},
            {14, 1}, {10, 1}, {3, 1}, {13, 4}
        };
        for (const auto& expected : setup) {
            expect(readCommand(*peer) == expected, "initial settings changed value or order");
        }
        expect(output->read_for(60ms) == 0 && !client->receivedIq() && *notifications == 0,
               "greeting or connection confirmed playback without IQ");

        const uint8_t first[] = {255, 0, 128};
        write(*peer, first, sizeof(first));
        expect(output->read_for(2s) == 1, "first sample was not published");
        expect(output->readBuf[0].re == 127.0f / 128.0f && output->readBuf[0].im == -1.0f,
               "greeting bytes altered the first sample");
        output->flush();
        expect(waitFor([&] { return client->receivedIq() && *notifications == 1; }), "first IQ was not signalled once");

        const uint8_t rest[] = {255, 0, 128};
        write(*peer, rest, sizeof(rest));
        expect(output->read_for(2s) == 2, "IQ split across packets was lost");
        expect(output->readBuf[0].re == 0 && output->readBuf[0].im == 127.0f / 128.0f &&
               output->readBuf[1].re == -1.0f && output->readBuf[1].im == 0 && *notifications == 1,
               "IQ was misaligned at an odd packet boundary");
        output->flush();

        client->setFrequency(7200000);
        client->set(rtltcp::Setting::Ppm, uint32_t(-17));
        expect(readCommand(*peer) == std::make_pair(uint8_t(1), uint32_t(7200000)) &&
               readCommand(*peer) == std::make_pair(uint8_t(5), uint32_t(-17)),
               "live settings were dropped or reordered");
        peer->close();
        expect(waitFor([&] { return client->failureReason() != nullptr; }), "peer close did not end playback");
    }

    void checkRawIqRetry() {
        Listener listener;
        auto output = std::make_shared<rtltcp::Client::Stream>(16);
        const uint8_t samples[] = {255, 0, 128, 128};
        auto status = std::make_shared<rtltcp::GreetingStatus>();
        auto framed = rtltcp::openSession("127.0.0.1", listener.port, output, {}, false, status);
        auto framedPeer = listener.accept();
        write(*framedPeer, samples, sizeof(samples));
        expect(waitFor([&] { return framed->error() != nullptr; }) && !framed->client() &&
               framed->error()->find("RTL0") != std::string::npos && status->retryRawIq,
               "unrecognized greeting did not offer an explicit Raw IQ retry");
        uint8_t command[5];
        expect(waitFor([&] {
            expect(framedPeer->recv(command, sizeof(command), false, 25) <= 0, "framed attempt sent commands");
            return !framedPeer->isOpen();
        }), "framed attempt left its socket open");
        framed.reset();

        auto session = rtltcp::openSession("127.0.0.1", listener.port, output, {}, true);
        auto peer = listener.accept();
        write(*peer, samples, sizeof(samples));
        expect(waitFor([&] { return session->client() != nullptr; }), "headerless mode waited for a greeting");
        session->client()->start({7100000, 250000});
        for (int i = 0; i < 9; ++i) { (void)readCommand(*peer); }
        expect(output->read_for(2s) == 2, "headerless mode consumed the first samples");
        expect(output->readBuf[0].re == 127.0f / 128.0f && output->readBuf[0].im == -1.0f,
               "headerless mode changed the first sample");
        output->flush();
    }

    void checkGreetingFailures() {
        Listener listener;
        auto output = std::make_shared<rtltcp::Client::Stream>(16);
        auto status = std::make_shared<rtltcp::GreetingStatus>();
        auto silent = rtltcp::openSession("127.0.0.1", listener.port, output, {}, false, status);
        auto peer = listener.accept();
        expect(waitFor([&] { return silent->error() != nullptr; }, 5s) &&
               silent->error()->find("greeting timed out") != std::string::npos && status->retryRawIq,
               "timed-out greeting did not offer an explicit Raw IQ retry");
        silent.reset();

        status = std::make_shared<rtltcp::GreetingStatus>();
        auto incomplete = rtltcp::openSession("127.0.0.1", listener.port, output, {}, false, status);
        peer = listener.accept();
        write(*peer, greeting, 4);
        expect(waitFor([&] { return incomplete->error() != nullptr; }, 5s) &&
               incomplete->error()->find("Incomplete RTL0 greeting") != std::string::npos && !status->retryRawIq,
               "incomplete RTL0 greeting was treated as headerless IQ");
        incomplete.reset();
        peer.reset();
        listener.socket->stop();

        auto refused = rtltcp::openSession("127.0.0.1", listener.port, output, {}, false, status);
        expect(waitFor([&] { return refused->error() != nullptr; }, 6s) && !refused->error()->empty() &&
               !refused->client() && !status->retryRawIq,
               "TCP refusal did not report a reason or was treated as headerless IQ");
    }
}

int main() {
    return test_support::run("rtl_tcp_client_tests", [] {
        checkBlockedConnection();
        checkPlaybackAndReplacement();
        checkRawIqRetry();
        checkGreetingFailures();
    });
}
