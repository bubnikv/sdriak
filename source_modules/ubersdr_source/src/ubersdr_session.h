#pragma once

#include "ubersdr_client.h"

#include <dsp/buffer/prebuffer.h>
#include <signal_path/spectrum_frame.h>

#include <array>
#include <condition_variable>
#include <deque>
#include <memory>
#include <optional>

namespace ubersdr {
    using Clock = std::chrono::steady_clock;
    using IqOutput = dsp::stream<dsp::complex_t>;

    struct Endpoint {
        std::string baseUrl;
        std::string password;
        std::string sessionId;
        int minMarginDb = 0; // Reduced-depth IQ on every stream; 0 is lossless.
    };

    class IqStream {
    public:
        IqStream(const Endpoint& endpoint, std::shared_ptr<IqOutput> output, std::string mode,
                 double frequency, int rate, int bufferMs, double window, int slot = 0, std::string vfo = {});

        // The connection worker owns both operations. The UI can retire the
        // input immediately, waking a WebSocket reader blocked in swap().
        void open();
        void close();
        void retire();
        void runSecondary();
        // The graph owner calls this after applying the first IQ rate/route.
        void activate();

        IqOutput* output() const { return m_output.get(); }
        const std::string& mode() const { return m_mode; }
        bool connected() const { return m_client.connected(); }
        int sampleRate() const { return m_rate.load(); } // Published from the first decoded block.
        bool firstIqTimedOut(Clock::time_point now) const;
        const std::string* failure() const { return m_failed ? &m_error : nullptr; }
        float power() const { return m_power.load(); }
        float arrivalRatio() const { return m_arrivalRatio.load(); }
        bool linkSlow() const { return m_linkSlow.load(); }
        double committedWindow() const { return m_committedWindow.load(); }
        void setInverted(bool inverted) { m_inverted = inverted; }
        void setWindowLive(bool live);
        bool tune(double frequency, double window, Clock::time_point now);
        void commitStaleTune(Clock::time_point now);
        Clock::time_point playoutAt(uint64_t timestampNanos);

    private:
        struct PendingTune {
            double frequency;
            double window;
            Clock::time_point sentAt;
            uint64_t generation;
        };
        struct PacketPosition {
            uint64_t first = 0;
            int count = 0;
        };
        struct TimeMark {
            uint64_t timestamp = 0;
            uint64_t index = 0;
        };

        void fail(std::string reason);
        void receiveIq(const UberSDRClient::PacketInfo& info, const dsp::complex_t* samples, int count);
        void receiveStatus(const nlohmann::json& status);
        void schedulePrimaryEcho(uint64_t first, int count);
        void scheduleSecondaryEcho(const PendingTune& tune);
        void mute(int samples, uint64_t generation);
        void commit(double window, uint64_t generation);
        void recordTime(uint64_t timestamp, uint64_t index);
        void measureArrival(int count);

        const Endpoint m_endpoint;
        const std::shared_ptr<IqOutput> m_output;
        const std::string m_mode;
        const double m_frequency;
        const int m_nominalRate;
        const int m_bufferMs;
        const int m_slot;
        const std::string m_vfo;

        UberSDRClient m_client;
        IqOutput m_raw;
        dsp::buffer::PrebufferedLink<dsp::complex_t> m_link;
        bool m_linkInitialized = false; // Lifecycle worker only.
        std::atomic<bool> m_retired{false};
        std::mutex m_lifecycleMutex;
        std::condition_variable m_lifecycleChanged;
        bool m_activated = false;
        std::atomic<Clock::duration::rep> m_openedAt{0};
        std::atomic<int> m_rate{0};
        std::atomic<bool> m_failed{false};
        std::string m_error;
        std::atomic<bool> m_inverted{false};
        std::atomic<float> m_power{-999.0f};
        std::atomic<float> m_arrivalRatio{1.0f};
        std::atomic<bool> m_linkSlow{false};

        std::atomic<bool> m_windowLive{false};
        std::atomic<uint64_t> m_windowGeneration{0};
        std::atomic<double> m_committedWindow;
        std::mutex m_tuneMutex;
        std::deque<PendingTune> m_pending;
        // Only the receive thread uses packet positions and the current echo.
        std::optional<PendingTune> m_echo;
        int m_packetsAfterEcho = 0;
        PacketPosition m_previous, m_last;
        uint64_t m_pushed = 0;
        int m_linkRate;
        Clock::time_point m_guardStart{};
        uint64_t m_guardSamples = 0;
        int m_slowWindows = 0;

        std::mutex m_timeMutex;
        std::array<TimeMark, 512> m_timeRing{};
        size_t m_timeHead = 0;
        size_t m_timeCount = 0;
    };

    // One admitted receiver. Spectrum keeps its socket across primary IQ
    // width changes. The latest requested primary replaces the queued one.
    class ReceiverSession {
    public:
        ReceiverSession(std::string baseUrl, std::string password, bool serverWaterfall, int minMarginDb);
        void run();
        void cancel();
        void replacePrimary(std::shared_ptr<IqStream> stream);

        const Endpoint& endpoint() const { return m_endpoint; }
        const UberSDRClient::Admission* admission() const { return m_admitted ? &m_admission : nullptr; }
        Clock::time_point admittedAt() const { return m_admittedAt; } // After admission().
        const std::string* failure() const { return m_failed ? &m_error : nullptr; }
        bool spectrumConnected() const { return m_spectrum.connected(); }
        bool zoom(double frequency, double bandwidth) { return m_spectrum.zoom(frequency, bandwidth); }
        bool pan(double frequency, double bandwidth) { return m_spectrum.pan(frequency, bandwidth); }
        UberSpectrumClient::Config spectrumConfig();
        void setSpectrumView(double offset, double centre, bool inverted);
        void publishSpectrum(bool publish) { m_publishFrames = publish; }
        Clock::time_point lastFrame() const { return Clock::time_point(Clock::duration(m_lastFrame.load())); }
        Clock::time_point lastRateLimit() const { return Clock::time_point(Clock::duration(m_lastRateLimit.load())); }

    private:
        void runPrimary();
        void receiveSpectrum(const UberSpectrumClient::Frame& frame);

        const Endpoint m_endpoint;
        const bool m_useSpectrum;
        std::atomic<bool> m_cancelled{false};
        std::mutex m_requestsMutex;
        std::condition_variable m_requests;
        std::shared_ptr<IqStream> m_nextPrimary;
        std::shared_ptr<IqStream> m_spectrumPrimary;

        UberSDRClient::Admission m_admission;
        Clock::time_point m_admittedAt{};
        std::atomic<bool> m_admitted{false};
        std::atomic<bool> m_failed{false};
        std::string m_error;

        UberSpectrumClient m_spectrum;
        std::mutex m_spectrumConfigMutex;
        UberSpectrumClient::Config m_spectrumConfig;
        std::atomic<bool> m_publishFrames{false};
        std::atomic<Clock::duration::rep> m_lastFrame{0};
        std::atomic<Clock::duration::rep> m_lastRateLimit{0};
        std::atomic<double> m_tuningOffset{0.0};
        std::atomic<double> m_centre{0.0};
        std::atomic<bool> m_inverted{false};
        SpectrumFrame m_frame;
    };
}
