#include "fake_receiver.h"

namespace {
    using namespace fake_receiver;

    void testSession() {
        Server server(24930);
        auto output = std::make_shared<owrx::Session::Stream>(8192);
        auto pending = owrx::Session::open(server.url(), output, 0);
        auto stalled = server.accept(); // Leave the HTTP upgrade unanswered.
        const auto begin = Clock::now();
        pending->retire();
        auto session = owrx::Session::open(server.url(), output, 0);
        expect(Clock::now() - begin < 250ms, "retirement or retry waited for the upgrade");
        auto peer = server.accept();
        peer.greet();
        expect(waitFor([&] { return session->configAt() != Clock::time_point{} && session->client().hasIqMode(); }),
               "the receiver did not publish its profile and mode list");
        peer.sendIq();
        expect(output->read_for(70ms) == 0 && !session->hasIq(), "unsolicited IQ confirmed playback before setup");
        expect(session->startIq(1450.0), "the IQ setup was rejected");
        const auto start = nlohmann::json::parse(peer.readText());
        const auto params = nlohmann::json::parse(peer.readText())["params"];
        expect(start["action"] == "start" && params["mod"] == "iq" && params["offset_freq"] == 1450,
               "IQ setup commands arrived out of order or with the wrong offset");
        expect(!session->hasIq(), "a complete profile confirmed playback without decoded data");
        peer.sendIq();
        expect(waitFor([&] { return session->hasIq(); }), "the first decoded block did not confirm playback");
        expect(output->read_for(1s) == 224, "decoded IQ did not reach the source stream");
        output->flush();

        session->setBufferMs(150);
        expect(waitFor([&] {
            if (session->bufferedSamples() > 0) { return true; }
            peer.sendIq();
            std::this_thread::sleep_for(20ms);
            return session->bufferedSamples() > 0;
        }), "the live buffer change did not activate the prebuffer");
        session->setBufferMs(0);
        expect(waitFor([&] { return session->bufferedSamples() == 0; }), "the live buffer change did not restore bypass");
        if (output->read_for(0ms) > 0) { output->flush(); }
        peer.sendIq();
        expect(output->read_for(1s) == 224, "IQ did not resume through bypass");
        output->flush();

        // Leave the downstream reader stopped while changing buffer mode and
        // retiring. The next socket cannot open until the old writer exits.
        for (int i = 0; i < 8; ++i) { peer.sendIq(); }
        std::this_thread::sleep_for(60ms);
        const auto stop = Clock::now();
        session->setBufferMs(150);
        session->retire();
        expect(Clock::now() - stop < 250ms, "retirement waited for the blocked DSP reader");
        auto replacement = owrx::Session::open(server.url(), output, 150);
        auto next = server.accept();
        next.greet();
        expect(waitFor([&] { return replacement->configAt() != Clock::time_point{}; }), "the replacement missed its profile");
        expect(!replacement->hasIq(), "the retired receiver admitted replacement playback");
        next.socket->close();
        expect(waitFor([&] { return replacement->error() != nullptr; }), "peer closure did not publish a terminal outcome");
        std::weak_ptr<owrx::Session> lifetime = replacement;
        replacement->retire();
        replacement.reset();
        owrx::Session::waitForShutdown();
        expect(lifetime.expired(), "shutdown returned before the receiver was released");
    }
}

int main() {
    return test_support::run("OpenWebRX+ session", testSession);
}
