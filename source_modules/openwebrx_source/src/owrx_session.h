#pragma once

#include "owrx_client.h"

#include <dsp/buffer/prebuffer.h>
#include <signal_path/spectrum_frame.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <optional>

namespace owrx {
    class Session {
    public:
        using Clock = std::chrono::steady_clock;
        using Stream = dsp::stream<dsp::complex_t>;
        static constexpr auto kMoveInterval = std::chrono::milliseconds(250);

        static std::shared_ptr<Session> open(std::string url, std::shared_ptr<Stream> output, int bufferMs);
        static void waitForShutdown();
        void retire();
        void setBufferMs(int ms);

        // The UI may inspect metadata. The session owns the client's lifetime.
        const OpenWebRxClient& client() const { return m_client; }
        bool selectProfile(const std::string& profile) { return m_client.selectProfile(profile); }
        Clock::time_point openedAt() const { return timeFrom(m_openedAt); }
        Clock::time_point connectedAt() const { return timeFrom(m_connectedAt); }
        Clock::time_point configAt() const { return timeFrom(m_configAt); }
        Clock::time_point lastFrame() const { return timeFrom(m_lastFrame); }
        const std::string* error() const { return m_failed ? &m_error : nullptr; }
        bool hasIq() const { return m_hasIq.load(); }
        bool takeProfileChange() { return m_profileChanged.exchange(false); }
        float arrivalRatio() const { return m_arrivalRatio.load(); }
        bool linkSlow() const { return m_linkSlow.load(); }
        size_t bufferedSamples() const { return m_bufferedSamples.load(); }

        bool startIq(double offset);
        bool setOffset(double offset, std::optional<double> window, Clock::time_point now);
        void setSpectrumView(double centre, double span, bool inverted);
        void setWindowActive(bool active);

    private:
        struct Move {
            double window;
            Clock::time_point queuedAt;
            bool committed = false;
        };
        struct SpectrumView {
            double centre = 0.0;
            double span = 0.0;
            bool inverted = false;
        };

        Session(std::string url, std::shared_ptr<Stream> output, int bufferMs);
        void run();
        void configureBuffer(int ms);
        void fail(std::string reason);
        void receiveIq(const dsp::complex_t* samples, int count);
        void receiveFft(const float* bins, int count);
        void scheduleMoves(Clock::time_point now, int count);
        void measureArrival(int count);
        static Clock::time_point timeFrom(Clock::duration::rep ticks) { return Clock::time_point(Clock::duration(ticks)); }

        const std::string m_url;
        const std::shared_ptr<Stream> m_output;
        const int m_initialBufferMs;
        OpenWebRxClient m_client;
        Stream m_raw{8192};
        dsp::buffer::PrebufferedLink<dsp::complex_t> m_link;

        std::mutex m_lifecycleMutex;
        std::condition_variable m_changed;
        std::optional<int> m_nextBufferMs;
        std::atomic<bool> m_retired{false};
        std::atomic<bool> m_failed{false};
        std::mutex m_errorMutex;
        std::string m_error;
        std::atomic<Clock::duration::rep> m_openedAt{0}, m_connectedAt{0}, m_configAt{0}, m_lastFrame{0};
        std::atomic<bool> m_hasIq{false};
        std::atomic<bool> m_profileChanged{false};
        std::atomic<float> m_arrivalRatio{1.0f};
        std::atomic<bool> m_linkSlow{false};
        std::atomic<size_t> m_bufferedSamples{0};

        std::mutex m_controlMutex;
        bool m_iqRequested = false;
        std::deque<Move> m_moves;
        SpectrumView m_view;
        std::atomic<bool> m_windowActive{false};
        std::atomic<uint64_t> m_windowGeneration{0};

        // WebSocket receive thread only.
        SpectrumFrame m_frame;
        uint64_t m_samplesPushed = 0;
        Clock::time_point m_guardStart{};
        uint64_t m_guardSamples = 0;
        int m_slowWindows = 0;
    };
}
