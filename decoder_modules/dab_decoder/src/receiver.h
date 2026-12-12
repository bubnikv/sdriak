#pragma once

#include <chrono>
#include <complex>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <dsp/types.h>

namespace dab {
    inline constexpr int SAMPLE_RATE = 2048000;

    struct Service {
        int subchannel;
        std::string label;
        bool dabPlus;
    };

    struct Reception {
        std::string ensemble;
        std::vector<Service> services;
        std::string dynamicLabel;
        int selected = -1;
        std::chrono::steady_clock::time_point lastFrame{};
    };

    struct Audio {
        int frames;
        int sampleRate;
        unsigned generation;
    };

    // Mode I receiver for Band III broadcasts. Feed IQ from a single producer;
    // the OFDM engine calls into the service decoder on its own thread.
    class Receiver {
    public:
        Receiver();
        ~Receiver();

        void process(const std::complex<float>* iq, std::size_t count);
        void select(int subchannel);
        Reception reception() const;
        Audio readAudio(dsp::stereo_t* output, int capacity);

    private:
        struct Impl;
        std::unique_ptr<Impl> impl;
    };
}
