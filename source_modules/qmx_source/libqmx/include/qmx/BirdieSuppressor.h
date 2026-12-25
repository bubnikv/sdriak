#pragma once

#include "PllSetting.h"

#include <complex>
#include <cstddef>
#include <vector>

// Phase-coherent suppressor of the QMX receiver's own birdies.
//
// Every birdie sits at f = +-(p * LO - F), F being a multiple of a clock locked to the radio's 25 MHz reference.
// The LO follows from the PLL registers (CAT command "PL;"), the audio sample rate is locked to the same reference,
// thus the frequencies are known exactly. Only the complex amplitudes are tuned, starting from zero.
// No measured amplitudes or phases are used. See SUPPRESSOR.md.
//
// Not thread safe: call everything from the thread delivering the samples. No allocation in process().
namespace qmx {

    class BirdieSuppressor {
    public:
        using Sample = std::complex<float>;

        // True audio sample rate of the QMX: 25 MHz * 117 / (17 * 28 * 128), not 48000 Hz.
        static constexpr double kSampleRate = 25e6 * 117.0 / (17.0 * 28.0 * 128.0);
        static constexpr std::size_t kMaxLines = 160;

        struct Stats {
            bool active = false;        // subtracting (not settling, not acquiring)
            int tracked = 0;            // birdie frequencies in the passband
            int subtracted = 0;         // of these standing out of the noise
            float removedDbfs = -200.f; // their total power
        };

        BirdieSuppressor();

        // Averaging time after the fast start. Longer protects steady carriers better, shorter follows drift faster.
        void setTimeConstant(double seconds);

        // New LO: pass settleSeconds of samples unchanged (they may still belong to the old LO), then acquire.
        // An invalid setting means "LO unknown" and turns the suppressor into a bypass.
        void retune(const PllSetting& pll, double settleSeconds = 0.2);

        // In place, any number of samples, no delay.
        void process(Sample* samples, std::size_t count);

        Stats stats() const;
        std::vector<double> lineFrequencies() const;

    private:
        enum class State { Bypass, Settle, Acquire, Track };

        static constexpr std::size_t kBlock = 1024;             // samples between two amplitude updates
        static constexpr std::size_t kAcquire = 12 * kBlock;    // 0.256 s

        static constexpr std::size_t kStep = 16;                // samples per step of the vector loops

        // Phasor e^{j2pi n f} of a line for n = 0 .. kStep - 1, and the rotation by kStep samples.
        struct Rotation {
            float re[kStep], im[kStep], stepRe, stepIm;
        };

        // Real and imaginary parts apart, zero padded to a multiple of kStep.
        struct Buffer {
            float re[kBlock], im[kBlock];
        };

        struct Line {
            double freq = 0.0;      // Hz
            Rotation rotation = {};
            double phase = 0.0;     // cycles, at the start of the current chunk
            std::complex<double> amp;       // estimate
            std::complex<double> sum;       // correlation being accumulated
            double noise = 0.0;     // variance of the correlation of one block
            bool significant = false;
        };

        void buildLines(double lo);
        bool full() const { return lines.size() > kMaxLines; }  // kMaxLines and DC
        void addLine(double freq);
        void pushLine(double freq);
        static void addTone(Buffer& out, std::size_t count, const Line& line);
        static std::complex<double> correlate(const Buffer& in, std::size_t count, const Line& line);
        void acquireChunk(const Sample* in, std::size_t count);
        void finishAcquire();
        void trackChunk(Sample* io, std::size_t count);
        void correlateLines(std::size_t count);
        void updateAmplitudes();
        void updateSignificance();

        std::vector<Line> lines;    // lines[0] is DC: tracked, so that it does not disturb the others, never subtracted
        State state = State::Bypass;
        std::size_t position = 0;   // samples since the start of the state, resp. since the end of settling
        std::size_t blockFill = 0;
        std::size_t settle = 0;
        double tau = 10.0;
        double acquirePower = 0.0;
        Buffer model, rest, residual;
        std::vector<std::complex<double>> gram, rhs;
    };
}
