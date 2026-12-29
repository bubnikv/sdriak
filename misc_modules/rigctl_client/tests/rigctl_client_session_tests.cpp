#include "rigctl_client.h"
#include "test_support.h"

#include <utils/net.h>
#include <utils/session_worker.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>

namespace {
    using test_support::expect;
    using Session = rigctl_client::Session;
    using Status = Session::Status;
    using Connection = rigctl_client::Connection;
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    template<class Predicate>
    bool waitFor(Predicate condition, std::chrono::milliseconds timeout = 2s) {
        const auto deadline = Clock::now() + timeout;
        for (;;) {
            if (condition()) { return true; }
            if (Clock::now() >= deadline) { return false; }
            std::this_thread::sleep_for(2ms);
        }
    }

    class Fixture {
    public:
        Fixture() {
            for (; port < 24850; ++port) {
                try { listener = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve a rigctl loopback port");
        }

        std::shared_ptr<net::Socket> accept() {
            auto peer = listener->accept(nullptr, 2000);
            expect(peer != nullptr, "rigctl client did not connect");
            return peer;
        }

        int port = 24830;
        std::shared_ptr<net::Listener> listener;
    };

    class Runner {
    public:
        ~Runner() { stop(); }

        std::shared_ptr<Session> start(int port) {
            stop();
            auto next = std::make_shared<Session>("127.0.0.1", port);
            worker.submit([next] { next->run(); });
            session = next;
            return next;
        }

        void stop() {
            if (session) { session->cancel(); }
            session.reset();
        }

    private:
        SessionWorker worker;
        std::shared_ptr<Session> session;
    };

    void expectCommand(net::Socket& peer, const std::string& command) {
        std::string wire;
        const auto deadline = Clock::now() + 1s;
        while (Clock::now() < deadline && peer.isOpen() && wire.size() < 128) {
            uint8_t byte;
            if (peer.recv(&byte, 1, false, 25) <= 0) { continue; }
            if (byte == '\n') {
                expect(wire == command, ("unexpected rigctl command " + wire).c_str());
                return;
            }
            wire += char(byte);
        }
        throw std::runtime_error("incomplete rigctl command");
    }

    void reply(net::Socket& peer, const std::string& text) {
        const auto deadline = Clock::now() + 500ms;
        for (size_t sent = 0; sent < text.size();) {
            expect(peer.isOpen() && Clock::now() < deadline, "fixture reply did not finish");
            const int count = peer.send(reinterpret_cast<const uint8_t*>(text.data() + sent), text.size() - sent);
            if (count > 0) { sent += count; }
            else { std::this_thread::sleep_for(2ms); }
        }
    }

    void connected(Session& session, net::Socket& peer, const std::string& response = "7115000\n") {
        expectCommand(peer, "f");
        reply(peer, response);
        expect(waitFor([&] { return session.status() != Status::Connecting; }), "missing rigctl connection outcome");
        if (session.status() == Status::Failed) { throw std::runtime_error(session.error()); }
    }

    void waitClosed(net::Socket& peer) {
        expect(waitFor([&] {
            uint8_t byte;
            const int count = peer.recv(&byte, 1, false, 20);
            expect(count <= 0, "a cancelled rigctl session sent another command");
            return !peer.isOpen();
        }), "worker did not close the old rigctl peer");
    }

    void orderedLatestTune() {
        Fixture fixture;
        Runner runner;
        auto session = runner.start(fixture.port);
        auto peer = fixture.accept();
        connected(*session, *peer, "7115000.25\r\n");
        expect(session->initialFrequency() == 7115000.25, "the worker did not publish the rig's frequency");

        uint8_t byte;
        expect(peer->recv(&byte, 1, false, 60) == 0, "connecting issued an unsolicited tune");
        session->tune(7100000.25);
        expectCommand(*peer, "F 7100000.250000");
        session->tune(7200000);
        session->tune(7300000);
        session->tune(7400000.5);
        expect(peer->recv(&byte, 1, false, 100) == 0, "a tune overlapped an in-flight reply");
        reply(*peer, "RPR");
        std::this_thread::sleep_for(65ms);
        reply(*peer, "T -8\r\n");

        expectCommand(*peer, "F 7400000.500000");
        expect(session->tuneStatus() == 0, "a superseded rejection was published");
        reply(*peer, "RPRT -12\n");
        expect(waitFor([&] { return session->tuneStatus() == -12; }) && session->status() == Status::Connected,
               "the peer's rejection did not remain a connected tune outcome");

        session->tune(7400000.5);
        expectCommand(*peer, "F 7400000.500000");
        reply(*peer, "RPRT +0\r\n");
        session->tune(7450000);
        expectCommand(*peer, "F 7450000.000000");
        expect(session->tuneStatus() == 0, "a successful retry did not clear the rejection");
        reply(*peer, "RPRT 0\n");
        peer->close();
        expect(waitFor([&] { return session->status() == Status::Failed; }) && session->error().find("disconnected") != std::string::npos,
               "the idle rigctl connection missed peer EOF");
    }

    void cancellationAndReplacement() {
        Fixture fixture;
        Runner runner;
        auto old = runner.start(fixture.port);
        auto oldPeer = fixture.accept();
        connected(*old, *oldPeer);
        old->tune(8800000);
        expectCommand(*oldPeer, "F 8800000.000000");
        old->tune(8900000);

        const auto stopped = Clock::now();
        auto replacement = runner.start(fixture.port);
        auto newPeer = fixture.accept();
        // A server that can't read the rig should still accept explicit tunes.
        connected(*replacement, *newPeer, "RPRT -11\n");
        expect(!replacement->initialFrequency() && replacement->frequencyReadStatus() == -11,
               "a read rejection did not leave the frequency unknown");
        expect(Clock::now() - stopped < 750ms, "retry waited for the retired command's reply deadline");
        waitClosed(*oldPeer);
        old->tune(9000000); // An outstanding producer can still hold the retired request.
        uint8_t byte;
        expect(newPeer->recv(&byte, 1, false, 65) == 0, "retired tune leaked into the replacement session");

        replacement->tune(9100000.125);
        expectCommand(*newPeer, "F 9100000.125000");
        reply(*newPeer, "RPRT 0\n");
    }

    void idleBytesAreDiscarded() {
        Fixture fixture;
        Runner runner;
        const auto session = runner.start(fixture.port);
        auto peer = fixture.accept();
        connected(*session, *peer);

        reply(*peer, std::string(2048, 'x'));
        std::this_thread::sleep_for(160ms);
        expect(session->status() == Status::Connected, "unsolicited idle data disconnected the client");
        reply(*peer, std::string(16384, 'x') + "\nRPRT -99\n");
        session->tune(7300000);
        expectCommand(*peer, "F 7300000.000000");
        reply(*peer, "RPRT -7\n");
        expect(waitFor([&] { return session->tuneStatus() == -7; }) && session->status() == Status::Connected,
               "idle bytes were parsed as the tune reply");

        reply(*peer, "idle data before EOF\n");
        peer->close();
        expect(waitFor([&] { return session->status() == Status::Failed; }) &&
               session->error().find("disconnected") != std::string::npos, "discarding idle data hid EOF");
    }

    void firstConnectionAfterFailureReadsFrequency() {
        Fixture fixture;
        Connection connection;
        using State = Connection::State;
        using Update = Connection::Update;
        Clock::time_point now{};

        // Repeat after Stop to cover a fresh Start on the same connection owner.
        for (int i = 0; i < 2; ++i) {
            fixture.listener->stop();
            connection.start("127.0.0.1", fixture.port);
            expect(waitFor([&] { return connection.tick(now) == Update::Disconnected; }, 6s),
                   "initial connection refusal did not schedule a retry");
            fixture.listener = net::listen("127.0.0.1", fixture.port);

            now += 1s;
            connection.tick(now);
            auto peer = fixture.accept();
            expectCommand(*peer, "f");
            reply(*peer, "7100000\n");
            auto update = Update::None;
            expect(waitFor([&] {
                update = connection.tick(now);
                return update != Update::None;
            }) && update == Update::Connected && connection.state() == State::Connected && connection.error().empty() &&
                   connection.initialFrequency() == 7100000, "first successful connection did not read the rig");
            uint8_t byte;
            expect(peer->recv(&byte, 1, false, 100) == 0 && peer->isOpen(),
                   "first successful connection sent an unsolicited rigctl command");
            connection.stop();
            waitClosed(*peer);
        }
    }

    void reconnectsWithoutRetuning() {
        Fixture fixture;
        Connection connection;
        using State = Connection::State;
        using Update = Connection::Update;
        Clock::time_point now{};
        auto awaitUpdate = [&](Update update, const char* message) {
            expect(waitFor([&] { return connection.tick(now) == update; }), message);
        };

        connection.start("127.0.0.1", fixture.port);
        auto peer = fixture.accept();
        expectCommand(*peer, "f");
        reply(*peer, "7100000\n");
        awaitUpdate(Update::Connected, "initial connection was not reported");
        auto originalTune = connection.tuneHandler();
        peer->close();
        awaitUpdate(Update::Disconnected, "lost rig did not start reconnecting");
        expect(connection.error().find("disconnected") != std::string::npos, "lost rig did not retain the reason");

        constexpr std::array delays{1s, 2s, 4s, 8s, 10s, 10s};
        for (size_t i = 0; i < delays.size(); ++i) {
            now += delays[i] - 1ms;
            expect(connection.state() == State::Reconnecting && connection.tick(now) == Update::None &&
                   !fixture.listener->accept(nullptr, 50), "rigctl retried before its backoff expired");
            now += 1ms;
            connection.tick(now);
            peer = fixture.accept();
            expectCommand(*peer, "f");
            if (i + 1 < delays.size()) {
                reply(*peer, "7100000oops\n");
                awaitUpdate(Update::Disconnected, "malformed frequency reply stopped retrying");
                expect(connection.error().find("frequency reply") != std::string::npos, "failed query lost its reason");
            }
            else {
                reply(*peer, "742");
                expect(connection.tick(now) == Update::None, "connection published a partial frequency reply");
                reply(*peer, "5000\n");
                awaitUpdate(Update::Connected, "rigctl did not reconnect when backoff expired");
                expect(connection.initialFrequency() == 7425000 && connection.error().empty(),
                       "reconnect did not publish the rig's new frequency");
                originalTune(6990000);
                uint8_t byte;
                expect(peer->recv(&byte, 1, false, 100) == 0 && peer->isOpen(), "reconnect sent an unsolicited tune");
                connection.tuneHandler()(7430000);
                expectCommand(*peer, "F 7430000.000000");
                reply(*peer, "RPRT 0\n");
            }
        }

        peer->close();
        awaitUpdate(Update::Disconnected, "second outage did not start retrying");
        now += 1s;
        connection.tick(now);
        peer = fixture.accept();
        expectCommand(*peer, "f");
        expect(connection.state() == State::Reconnecting, "connection reported success before the rig replied");
        connection.stop();
        waitClosed(*peer);
        expect(connection.tick(now + 30s) == Update::None && connection.state() == State::Idle &&
               !fixture.listener->accept(nullptr, 50), "Stop allowed a scheduled rigctl retry");
    }

    void failedReplies() {
        Fixture fixture;
        Runner runner;
        const auto run = runner.start(fixture.port);
        auto peer = fixture.accept();
        connected(*run, *peer);
        run->tune(7100000);
        expectCommand(*peer, "F 7100000.000000");
        reply(*peer, "RPRT 0oops\n");
        expect(waitFor([&] { return run->status() == Status::Failed; }) && run->error().find("status code") != std::string::npos,
               "a malformed status was accepted");
        waitClosed(*peer);

        const auto tooLong = runner.start(fixture.port);
        peer = fixture.accept();
        connected(*tooLong, *peer);
        tooLong->tune(7100000);
        expectCommand(*peer, "F 7100000.000000");
        reply(*peer, std::string(64, 'x'));
        expect(waitFor([&] { return tooLong->status() == Status::Failed; }) && tooLong->error().find("64 bytes") != std::string::npos,
               "an unterminated oversized reply was not rejected");
        waitClosed(*peer);

        const auto timed = runner.start(fixture.port);
        peer = fixture.accept();
        connected(*timed, *peer);
        timed->tune(7100000);
        expectCommand(*peer, "F 7100000.000000");
        std::this_thread::sleep_for(1200ms);
        reply(*peer, "\r\nRPRT 0\r\n");
        timed->tune(7200000);
        expectCommand(*peer, "F 7200000.000000");
        const auto sent = Clock::now();
        reply(*peer, "RP");
        std::this_thread::sleep_for(200ms);
        reply(*peer, "RT");
        std::this_thread::sleep_for(200ms);
        reply(*peer, " 0");
        expect(waitFor([&] { return timed->status() == Status::Failed; }, 3200ms)
               && timed->error().find("timed out") != std::string::npos, "a trickled reply extended the tune deadline");
        expect(Clock::now() - sent >= 2800ms, "rigctl tune expired before its reply deadline");
        waitClosed(*peer);
    }
}

int main() {
    return test_support::run("rigctl_client_session_tests", [] {
        orderedLatestTune();
        cancellationAndReplacement();
        idleBytesAreDiscarded();
        firstConnectionAfterFailureReadsFrequency();
        reconnectsWithoutRetuning();
        failedReplies();
    });
}
