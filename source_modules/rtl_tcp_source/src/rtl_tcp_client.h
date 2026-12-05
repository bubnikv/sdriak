#pragma once

#include <dsp/stream.h>
#include <dsp/types.h>
#include <utils/net.h>
#include <utils/source_session.h>

#include <deque>
#include <optional>

namespace rtltcp {
    enum class Setting : uint8_t {
        Frequency = 1,
        SampleRate = 2,
        GainMode = 3,
        Ppm = 5,
        RtlAgc = 8,
        DirectSampling = 9,
        OffsetTuning = 10,
        GainIndex = 13,
        BiasTee = 14
    };

    struct Settings {
        double frequency = 0;
        uint32_t sampleRate = 2400000;
        int ppm = 0;
        int directSampling = 0;
        int gainIndex = 0;
        bool rtlAgc = false;
        bool tunerAgc = false;
        bool biasTee = false;
        bool offsetTuning = false;
    };

    class Client {
    public:
        using Stream = dsp::stream<dsp::complex_t>;

        Client(std::shared_ptr<net::Socket> socket, Stream& output, const std::atomic<bool>& cancelled,
               std::function<void()> firstIq);
        ~Client();

        // The control owner supplies settings. Only the I/O worker touches
        // the socket. Later commands follow the initial setup on the wire.
        void start(Settings settings);
        void set(Setting setting, uint32_t value);
        void setFrequency(double frequency);
        bool receivedIq() const { return m_receivedIq.load(); }
        const char* failureReason() const { return m_error.load(); }

    private:
        using Clock = std::chrono::steady_clock;
        struct Command {
            Setting setting;
            uint32_t value;
        };

        bool stopped() const;
        void fail(const char* reason);
        bool send(Command command);
        void run();
        void streamIq(const Settings& settings);

        const std::shared_ptr<net::Socket> m_socket;
        Stream& m_output;
        const std::atomic<bool>& m_cancelled;
        const std::function<void()> m_firstIq;
        std::atomic<bool> m_receivedIq{false};
        std::atomic<const char*> m_error{nullptr};
        std::atomic<bool> m_closing{false};
        std::mutex m_mutex;
        std::condition_variable m_startReady;
        std::optional<Settings> m_settings;
        std::deque<Command> m_commands;
        std::thread m_worker;
    };

    using Session = SourceSession<Client>;

    struct GreetingStatus {
        std::atomic<bool> retryRawIq{false};
    };

    std::unique_ptr<Session> openSession(std::string host, uint16_t port, std::shared_ptr<Client::Stream> output,
                                         std::function<void()> firstIq = {}, bool rawIq = false,
                                         std::shared_ptr<GreetingStatus> greetingStatus = {});
}
