// net::Socket / net::Listener: close() from another thread. A blocked recv() or
// accept() must return, the port must be free afterwards, and a call still in
// progress must not touch the descriptor of a socket opened after the close.
// The last one shows as a data race on the descriptor under ThreadSanitizer.
#include <utils/net.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {
    using namespace std::chrono_literals;
    using clock_type = std::chrono::steady_clock;

    void require(bool condition, const char* message) {
        if (!condition) { throw std::runtime_error(message); }
    }

    // Ports below the Linux (32768+) and Windows (49152+) ephemeral ranges, and
    // apart from those of the other tests, which may run at the same time.
    std::shared_ptr<net::Listener> listenOnTestPort(int& port) {
        for (port = 24680; port < 24699; port++) {
            try { return net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        throw std::runtime_error("could not reserve a loopback test port");
    }

    using Pair = std::pair<std::shared_ptr<net::Socket>, std::shared_ptr<net::Socket>>;

    Pair connectPair(net::Listener& listener, int port) {
        auto client = net::connect("127.0.0.1", port, 2000);
        auto server = listener.accept(nullptr, 2000);
        require(client && server, "could not open a loopback connection");
        return { std::move(client), std::move(server) };
    }

    // Runs call() on a thread, closes under it and requires a prompt return.
    template <class Call, class Close>
    void closeDuring(const char* name, Call call, Close close) {
        std::atomic<bool> returned{false};
        std::thread worker([&] {
            call();
            returned = true;
        });
        std::this_thread::sleep_for(50ms);
        const bool waited = !returned;
        close();
        const auto deadline = clock_type::now() + 2s;
        while (!returned && clock_type::now() < deadline) { std::this_thread::sleep_for(2ms); }
        if (!returned) {
            // The worker cannot be unwound, so the join would hang.
            std::printf("FAIL %s: still blocked after close()\n", name);
            std::fflush(stdout);
            std::_Exit(2);
        }
        worker.join();
        require(waited, "the call returned before close()");
    }

    void closeWakesTcpReceive() {
        int port = 0;
        auto listener = listenOnTestPort(port);
        auto [client, server] = connectPair(*listener, port);
        int result = 1;
        uint8_t byte;
        closeDuring("TCP receive", [&, &client = client] { result = client->recv(&byte, 1); }, [&, &client = client] { client->close(); });
        require(result <= 0, "a receive across close() did not fail");
        require(!client->isOpen(), "socket open after close()");
        require(client->send(&byte, 1) < 0, "a closed socket accepted data");
    }

    void closeWakesUdpReceive() {
        auto socket = net::openudp("127.0.0.1", 9, "127.0.0.1", 24699);
        int result = 1;
        uint8_t byte;
        closeDuring("UDP receive", [&] { result = socket->recv(&byte, 1); }, [&] { socket->close(); });
        require(result <= 0, "a receive across close() did not fail");
        // The old object still exists: the last call must have freed the port.
        auto again = net::openudp("127.0.0.1", 9, "127.0.0.1", 24699);
        require(again->isOpen(), "the port was not freed");
    }

    void stopWakesAccept() {
        int port = 0;
        auto listener = listenOnTestPort(port);
        std::shared_ptr<net::Socket> accepted;
        closeDuring("accept", [&] { accepted = listener->accept(); }, [&] { listener->stop(); });
        require(!accepted, "a stopped listener accepted a connection");
        require(net::listen("127.0.0.1", port)->listening(), "the port was not freed");
    }

    void receiveTimeoutIsKept() {
        auto socket = net::openudp("127.0.0.1", 9, "127.0.0.1", 24699);
        uint8_t byte;
        for (const auto timeout : { 30ms, 250ms }) {
            const auto started = clock_type::now();
            require(socket->recv(&byte, 1, false, int(timeout.count())) == 0, "a silent receive did not time out");
            const auto took = clock_type::now() - started;
            require(took > timeout - 20ms && took < timeout + 1s, "wrong receive timeout");
        }
        require(socket->isOpen(), "a timeout closed the socket");
    }

    // select() can report data that the read then does not find: on Linux a
    // datagram with a bad checksum, here one that the other reader took.
    void goneDataKeepsTheTimeLimit() {
        auto socket = net::openudp("127.0.0.1", 9, "127.0.0.1", 24699);
        auto sender = net::openudp("127.0.0.1", 24699, "127.0.0.1", 0);
        std::atomic<bool> done{false};
        std::atomic<int> received{0}, errors{0}, running{2};
        auto read = [&] {
            uint8_t byte;
            while (!done) {
                const int count = socket->recv(&byte, 1, false, 20);
                if (count > 0) { received++; }
                if (count < 0) { errors++; }
            }
            running--;
        };
        std::thread first(read), second(read);
        const uint8_t byte = 'x';
        for (int i = 0; i < 300; i++) {
            sender->send(&byte, 1);
            std::this_thread::sleep_for(1ms);
        }
        done = true;
        const auto deadline = clock_type::now() + 2s;
        while (running > 0 && clock_type::now() < deadline) { std::this_thread::sleep_for(2ms); }
        if (running > 0) {
            std::printf("FAIL a receive hung past its time limit\n");
            std::fflush(stdout);
            std::_Exit(2);
        }
        first.join();
        second.join();
        require(received > 0 && errors == 0 && socket->isOpen(), "a read that found no data was reported as an error");
    }

    // Commands going out while the link drops, as in the SDRIAK server client.
    void sendDuringClose() {
        int port = 0;
        auto listener = listenOnTestPort(port);
        for (int round = 0; round < 40; round++) {
            auto [client, server] = connectPair(*listener, port);
            std::atomic<bool> sending{false};
            std::thread sender([&, &client = client] {
                const uint8_t old = 'o';
                while (client->isOpen()) {
                    client->send(&old, 1);
                    sending = true;
                }
            });
            while (!sending) { std::this_thread::yield(); }
            client->close();
            // Likely to get the number that was just freed.
            auto [next, nextServer] = connectPair(*listener, port);
            sender.join();
            uint8_t byte;
            require(nextServer->recv(&byte, 1, false, 5) == 0, "data for a closed socket reached the next one");
            require(next->isOpen(), "closing a socket closed the next one");
        }
    }
}

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
        { "close wakes a TCP receive", closeWakesTcpReceive },
        { "close wakes a UDP receive", closeWakesUdpReceive },
        { "stop wakes accept", stopWakesAccept },
        { "receive timeout is kept", receiveTimeoutIsKept },
        { "gone data keeps the time limit", goneDataKeepsTheTimeLimit },
        { "send during close", sendDuringClose },
    };
    int failures = 0;
    for (const auto& [name, fn] : tests) {
        try {
            fn();
            std::printf("PASS %s\n", name);
        }
        catch (const std::exception& e) {
            std::printf("FAIL %s: %s\n", name, e.what());
            failures++;
        }
        std::fflush(stdout);
    }
    return failures == 0 ? 0 : 1;
}
