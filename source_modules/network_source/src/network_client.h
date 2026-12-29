#pragma once

#include <dsp/stream.h>
#include <dsp/types.h>
#include <utils/net.h>
#include <utils/source_session.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

namespace network_source {
    enum class SampleType { Int8, Int16, Int32, Float32 };

    // Bytes of one I/Q pair.
    int sampleSize(SampleType type);

    struct Settings {
        std::string host;
        uint16_t port = 0;
        bool udp = false; // host is then the local address to listen on
        SampleType type = SampleType::Int16;
        double sampleRate = 1000000.0;
    };

    // Reads raw IQ from a connected or bound socket into the output stream.
    class Client {
    public:
        using Stream = dsp::stream<dsp::complex_t>;

        Client(std::shared_ptr<net::Socket> socket, const Settings& settings, Stream& output, const std::atomic<bool>& cancelled);
        ~Client();

        bool receivedIq() const { return m_receivedIq; }
        // Set when the connection has ended. Silence is not a failure: the
        // sender may start later.
        const char* failureReason() const { return m_error; }

    private:
        bool stopped() const { return m_cancelled || m_closing; }
        void run();
        void receive(uint8_t* buffer, int bufferSize, int blockBytes);
        bool publish(const uint8_t* data, int samples);

        const std::shared_ptr<net::Socket> m_socket;
        const bool m_udp;
        const SampleType m_type;
        const double m_sampleRate;
        Stream& m_output;
        const std::atomic<bool>& m_cancelled;
        std::atomic<bool> m_receivedIq{false};
        std::atomic<const char*> m_error{nullptr};
        std::atomic<bool> m_closing{false};
        std::thread m_worker;
    };

    using Session = SourceSession<Client>;

    // Resolves and connects on the session worker, never on the caller.
    std::unique_ptr<Session> openSession(Settings settings, std::shared_ptr<Client::Stream> output);
}
