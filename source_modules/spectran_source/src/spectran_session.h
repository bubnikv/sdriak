#pragma once

#include <dsp/stream.h>
#include <dsp/types.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace spectran {
    struct DeviceInfo {
        std::string label;
        std::wstring serial;
    };

    struct Rate {
        double clockHz;
        int divisor;
        const wchar_t* clockSetting;
        const wchar_t* decimationSetting;

        double hz() const { return clockHz / divisor; }
        bool operator==(const Rate& other) const { return clockHz == other.clockHz && divisor == other.divisor; }
    };

    enum class Compression { Auto, Raw, Compressed };
    enum class GainMode { Off, Peak, Power };

    struct Settings {
        double frequency = 100e6;
        Compression compression = Compression::Auto;
        GainMode gainMode = GainMode::Off;
        float refLevel = -20.0f;
        bool amp = false;
        bool preamp = false;

        bool operator==(const Settings& other) const;
    };

    struct RefBounds {
        float minimum = -20.0f;
        float maximum = 10.0f;
        float step = 0.5f;
    };

    struct Packet {
        const float* iq;
        size_t samples;
    };

    // Every method, including destruction, is called by one session worker.
    class Backend {
    public:
        virtual ~Backend() = default;
        virtual std::vector<DeviceInfo> scan() = 0;
        virtual std::vector<Rate> rates(const std::wstring& serial) = 0;
        virtual RefBounds start(const std::wstring& serial, const Rate& rate, const Settings& settings,
                                const std::function<bool()>& cancelled) = 0;
        virtual RefBounds apply(const Settings& settings) = 0;
        // A successful packet stays valid until consumePacket(). Nullopt means empty.
        virtual std::optional<Packet> nextPacket() = 0;
        virtual void consumePacket() = 0;
        virtual void stop() noexcept = 0;
    };

    std::unique_ptr<Backend> openRtsaBackend();

    class Session {
    public:
        using Stream = dsp::stream<dsp::complex_t>;
        using OpenBackend = std::function<std::unique_ptr<Backend>()>;

        struct Catalogue {
            uint64_t generation;
            std::vector<DeviceInfo> devices;
            std::optional<size_t> selected;
            std::vector<Rate> rates;
            std::string error;
        };

        struct Playback {
            uint64_t generation;
            bool streaming = false;
            RefBounds reference;
            std::string error;
        };

        static std::shared_ptr<Session> open(std::shared_ptr<Stream> output, OpenBackend factory,
                                             std::chrono::milliseconds firstIqTimeout);
        uint64_t discover(std::string preferred, bool rescan);
        std::optional<Catalogue> takeCatalogue();

        uint64_t play(std::wstring serial, Rate rate, Settings settings);
        void update(Settings settings);
        std::optional<Playback> takePlayback();
        void stop();
        void retire();
        // After every session has retired: waits until the worker has
        // stopped the device and shut the RTSA SDK down.
        static void waitForShutdown();

    private:
        struct DiscoveryRequest {
            uint64_t generation;
            std::string preferred;
            bool rescan;
        };

        struct PlayRequest {
            uint64_t generation;
            std::wstring serial;
            Rate rate;
            Settings settings;
        };

        Session(std::shared_ptr<Stream> output, OpenBackend factory, std::chrono::milliseconds firstIqTimeout);
        void run();
        void discover(const DiscoveryRequest& request);
        void capture(const PlayRequest& request);
        void publish(Playback result);
        Backend& backend();

        const std::shared_ptr<Stream> m_output;
        const OpenBackend m_factory;
        const std::chrono::milliseconds m_firstIqTimeout;
        std::mutex m_mutex;
        std::condition_variable m_changed;
        bool m_retired = false;
        uint64_t m_nextPlayback = 0;
        uint64_t m_nextDiscovery = 0;
        std::atomic<uint64_t> m_activePlayback{0};
        std::optional<DiscoveryRequest> m_discovery;
        std::optional<PlayRequest> m_play;
        std::optional<Catalogue> m_catalogue;
        std::optional<Playback> m_playback;
        Settings m_settings;

        // Worker only. The SDK and device catalogue stay on this thread.
        std::unique_ptr<Backend> m_backend;
        std::vector<DeviceInfo> m_devices;
    };
}
