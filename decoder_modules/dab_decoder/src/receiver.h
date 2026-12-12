#pragma once

#include <chrono>
#include <complex>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <dsp/types.h>

namespace dab {
    inline constexpr int SAMPLE_RATE = 2048000;

    struct Service {
        uint32_t id = 0;
        int subchannel = -1;
        std::string label;
        bool dabPlus = false;
        int bitrateKbps = 0;
        std::string protection;
    };

    enum class SyncState { Searching, ReadingReference, CoarseFrequency, FineTime, Locked };

    struct Signal {
        SyncState state = SyncState::Searching;
        float level = 0;
        float frequencyOffsetHz = 0;
        int framesRead = 0;
        int framesDesynced = 0;
    };

    // Decoder state of the playing service.
    struct AudioStatus {
        std::string codec;
        bool dabPlus = false;
        bool firecodeOk = false;
        bool reedSolomonOk = false;
        bool accessUnitsOk = false;
        bool decoderOk = false;
    };

    struct Slide {
        uint32_t transportId = 0;
        std::string name;
        std::shared_ptr<const std::vector<uint8_t>> image;
    };

    struct Reception {
        uint16_t ensembleId = 0;
        std::string ensemble;
        std::string time;
        std::vector<Service> services;
        uint32_t selected = 0;
        std::string dynamicLabel;
        AudioStatus audio;
        Slide slide;
        Signal signal;
        std::chrono::steady_clock::time_point lastFrame{};
    };

    struct Audio {
        int frames;
        int sampleRate;
        unsigned generation;
    };

    // Returns the service to play on an ensemble, or 0 when there is none.
    using ServicePreference = std::function<uint32_t(uint16_t ensembleId)>;

    // Mode I receiver for Band III broadcasts. Feed IQ from a single producer.
    // The OFDM engine demodulates on its own threads and hands each frame to a
    // service decoding thread, which the receiver owns.
    class Receiver {
    public:
        explicit Receiver(ServicePreference preference);
        ~Receiver();

        void process(const std::complex<float>* iq, std::size_t count);
        // Plays the service with this ID once the ensemble carries it.
        void select(uint32_t serviceId);
        Reception reception() const;
        Audio readAudio(dsp::stereo_t* output, int capacity);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
