#include "fake_receiver.h"

#include <utils/session_worker.h>

namespace {
    using namespace fake_receiver;

    void testSession() {
        Listener server(24860);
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
        Listener server(24860);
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
