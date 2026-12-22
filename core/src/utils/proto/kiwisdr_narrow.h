#pragma once
// KiwiSDR narrow mode: mono USB audio turned back into complex samples.
// The server sends the upper sideband from kLowCutHz to kHighCutHz above the
// dial as real samples. Shifting them down by kCentreHz and low-passing to
// ±kHalfWidthHz gives a complex window centred kCentreHz above the dial, free
// of the mirror image a real signal carries. The output keeps the input rate.
// Design: doc/todo/kiwisdr-narrow-mode.md.

#include <dsp/types.h>
#include <deque>
#include <vector>

class KiwiMonoToIq {
public:
    // The passband asked of the server (SET mod=usb low_cut=… high_cut=…).
    static constexpr double kLowCutHz = 100.0;
    static constexpr double kHighCutHz = 4900.0;
    // Centre of that passband: the window centre sits this far above the dial.
    static constexpr double kCentreHz = (kLowCutHz + kHighCutHz) / 2.0;
    // Usable half width after the conversion filter.
    static constexpr double kHalfWidthHz = 2350.0;

    explicit KiwiMonoToIq(double sampleRate);

    double sampleRate() const { return m_sampleRate; }
    // Filter delay in samples (the taps are symmetric).
    int delay() const { return (int)(m_taps.size() / 2); }

    // Forgets the filter history and the mixer phase: after a retune or a gap.
    void reset();

    // n mono samples in, n complex samples out (out may not alias in). A real
    // tone of amplitude a comes out as a complex tone of amplitude a * gain.
    void process(const float* in, int n, dsp::complex_t* out, float gain = 1.0f);

private:
    double m_sampleRate;
    std::vector<float> m_taps;
    std::vector<dsp::complex_t> m_work;   // history (taps - 1) followed by the new samples
    double m_phase = 0.0;
    double m_phaseStep;
};

// Noise floor of one mono packet, in LSB rms: the 20th percentile of the
// Hann-windowed bin powers between kLowCutHz and kHighCutHz, scaled so that
// white noise of rms s reads s. A keyed or steady carrier fills a few bins and
// leaves it alone. n must be a power of two (KiwiSDR packets are 512).
double kiwiNoiseFloorLsb(const float* lsb, int n, double sampleRate);

// The narrow mode's gain range-keeper: keeps the 16-bit noise floor between
// kLowLsb and kHighLsb without clipping, in kStepDb steps, rarely. It only
// decides; the client sends the gain, locates the step in the stream and
// undoes it there (doc/todo/kiwisdr-narrow-mode.md). Time is counted in
// samples, so it behaves the same offline.
class KiwiNarrowGain {
public:
    static constexpr int kStepDb = 6;
    static constexpr int kMinGainDb = 0;
    static constexpr int kMaxGainDb = 90;
    static constexpr double kLowLsb = 5.0;
    static constexpr double kHighLsb = 50.0;
    static constexpr double kNearFullScale = 30000.0;
    // Noise judged over this much signal; raising or lowering on the noise
    // waits this long after the last step. Clipping acts at once.
    static constexpr double kWindowSeconds = 2.0;
    static constexpr double kHoldSeconds = 10.0;

    KiwiNarrowGain(int gainDb, double sampleRate);

    int gainDb() const { return m_gainDb; }
    bool pending() const { return m_pending; }

    // One packet in LSB and its kiwiNoiseFloorLsb(). Returns the gain to send,
    // or -1 to keep the current one. After a request it waits for stepDone().
    int observe(const float* lsb, int n, double floorLsb);
    // The client has located the step in the stream.
    void stepDone();

private:
    int request(int gainDb);

    int m_gainDb;
    double m_sampleRate;
    bool m_pending = false;
    double m_sinceStep;                  // samples since the last step took effect
    std::deque<std::pair<double, double>> m_window;   // (samples, floor dB) per packet
    double m_windowSamples = 0.0;
    std::deque<double> m_peaks;          // per packet, over the same window
};
