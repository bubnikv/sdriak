#include "network_client.h"
#include "test_support.h"

#include <chrono>
#include <cstring>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using network_source::SampleType;
    using network_source::Settings;
    using test_support::expect;

    template <class Predicate>
    bool waitFor(Predicate ready, std::chrono::milliseconds limit = 2s) {
        const auto deadline = Clock::now() + limit;
        while (!ready() && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return ready();
    }

    struct Listener {
        Listener() {
            for (; port < 24995; ++port) {
                try { socket = net::listen("127.0.0.1", port); return; }
                catch (const std::exception&) {}
            }
            throw std::runtime_error("could not reserve a loopback port");
        }
        std::shared_ptr<net::Socket> accept() {
            auto peer = socket->accept(nullptr, 2000);
            expect(bool(peer), "the client did not connect");
            return peer;
        }
        uint16_t port = 24990;
        std::shared_ptr<net::Listener> socket;
    };

    template <class T>
    void send(net::Socket& peer, const std::vector<T>& values, size_t from, size_t bytes) {
        expect(peer.send((const uint8_t*)values.data() + from, bytes) == (int)bytes, "the test peer could not send");
    }

    std::shared_ptr<network_source::Client::Stream> makeOutput() {
        return std::make_shared<network_source::Client::Stream>(16);
    }

    // Reads until count samples have arrived, in whatever blocks they come.
    std::vector<dsp::complex_t> collect(network_source::Client::Stream& output, size_t count) {
        std::vector<dsp::complex_t> samples;
        const auto deadline = Clock::now() + 2s;
        while (samples.size() < count && Clock::now() < deadline) {
            const int got = output.read_for(50ms);
            if (got <= 0) { continue; }
            expect(got <= output.capacity(), "a block exceeded the stream");
            samples.insert(samples.end(), output.readBuf, output.readBuf + got);
            output.flush();
        }
        expect(samples.size() == count, "samples were lost or invented");
        return samples;
    }

    void checkTcpAlignment() {
        Listener listener;
        auto output = makeOutput();
        // 5 samples per block.
        auto session = network_source::openSession({ "127.0.0.1", listener.port, false, SampleType::Int16, 1000 }, output);
        auto peer = listener.accept();
        expect(waitFor([&] { return session->client() != nullptr; }), "the connection gave no client");
        expect(!session->client()->receivedIq(), "a connection alone counted as IQ");

        // 40 samples, cut inside a value and inside an I/Q pair, with pauses
        // long enough for the client to publish what it has.
        std::vector<int16_t> values(80);
        for (size_t i = 0; i < values.size(); ++i) { values[i] = int16_t(i * 256); }
        send(*peer, values, 0, 7);
        std::this_thread::sleep_for(60ms);
        send(*peer, values, 7, 6);
        std::this_thread::sleep_for(60ms);
        send(*peer, values, 13, values.size() * 2 - 13);
        const auto samples = collect(*output, 40);
        for (size_t i = 0; i < samples.size(); ++i) {
            expect(samples[i].re == values[2 * i] / 32768.0f && samples[i].im == values[2 * i + 1] / 32768.0f,
                   "IQ was misaligned by a split sample");
        }
        expect(session->client()->receivedIq() && !session->client()->failureReason(), "IQ was not noticed");

        // The last samples before the close still arrive.
        send(*peer, values, 0, 8);
        peer->close();
        expect(collect(*output, 2)[1].re == values[2] / 32768.0f, "the last samples were wrong");
        expect(waitFor([&] { return session->client()->failureReason() != nullptr; }), "the closed connection was not reported");
    }

    template <class T>
    void checkFormat(SampleType type, T value, float expected) {
        Listener listener;
        auto output = makeOutput();
        auto session = network_source::openSession({ "127.0.0.1", listener.port, false, type, 1000 }, output);
        auto peer = listener.accept();
        send(*peer, std::vector<T>{ value, T(-value) }, 0, 2 * sizeof(T));
        const auto samples = collect(*output, 1);
        expect(samples[0].re == expected && samples[0].im == -expected, "a sample format was converted wrongly");
    }

    void checkUdp() {
        auto output = makeOutput();
        constexpr uint16_t port = 24996;
        auto session = network_source::openSession({ "127.0.0.1", port, true, SampleType::Int8, 1000 }, output);
        expect(waitFor([&] { return session->client() != nullptr; }), "UDP did not open");
        // Neither silence nor an empty datagram ends the source.
        const uint8_t none = 0;
        // send() closes its socket after an empty datagram.
        net::openudp("127.0.0.1", port, "127.0.0.1", 0)->send(&none, 0);
        std::this_thread::sleep_for(100ms);
        expect(!session->client()->failureReason() && !session->client()->receivedIq(), "a silent sender was treated as an error");

        // Larger than the stream, with half a sample at the end that must
        // not shift the next datagram.
        auto sender = net::openudp("127.0.0.1", port, "127.0.0.1", 0);
        std::vector<int8_t> large(2 * 40 + 1, 64), next{ 32, -32 };
        send(*sender, large, 0, large.size());
        send(*sender, next, 0, next.size());
        const auto samples = collect(*output, 41);
        expect(samples[39].im == 0.5f && samples[40].re == 0.25f && samples[40].im == -0.25f, "datagrams were joined");
    }

    void checkStopWhileBlocked() {
        Listener listener;
        auto output = makeOutput();
        auto session = network_source::openSession({ "127.0.0.1", listener.port, false, SampleType::Int8, 1000 }, output);
        auto peer = listener.accept();
        // Nobody reads the output, so the client blocks in the stream.
        send(*peer, std::vector<int8_t>(200, 1), 0, 200);
        expect(waitFor([&] { return session->client() && session->client()->receivedIq(); }), "no IQ arrived");
        std::this_thread::sleep_for(50ms);
        session.reset();
        output->stopWriter();
        uint8_t byte;
        expect(waitFor([&] { peer->recv(&byte, 1, false, 25); return !peer->isOpen(); }), "Stop left the connection open");

        // The same stream serves the next session.
        output->flush();
        session = network_source::openSession({ "127.0.0.1", listener.port, false, SampleType::Int8, 1000 }, output);
        peer = listener.accept();
        send(*peer, std::vector<int8_t>{ 64, 64 }, 0, 2);
        expect(waitFor([&] { return session->client() && session->client()->receivedIq(); }), "the next session delivered nothing");
    }
}

int main() {
    return test_support::run("network_client_tests", [] {
        checkTcpAlignment();
        checkFormat<int8_t>(SampleType::Int8, 64, 0.5f);
        checkFormat<int16_t>(SampleType::Int16, 16384, 0.5f);
        checkFormat<int32_t>(SampleType::Int32, 1 << 30, float(1 << 30) / 2147483647.0f);
        checkFormat<float>(SampleType::Float32, 0.5f, 0.5f);
        checkUdp();
        checkStopWhileBlocked();
    });
}
