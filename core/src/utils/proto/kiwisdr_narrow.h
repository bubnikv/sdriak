#pragma once
// KiwiSDR narrow mode: mono USB audio turned back into complex samples.
// The server sends the upper sideband from kLowCutHz to kHighCutHz above the
// dial as real samples. Shifting them down by kCentreHz and low-passing to
// ±kHalfWidthHz gives a complex window centred kCentreHz above the dial, free
// of the mirror image a real signal carries. The output keeps the input rate.
// Design: doc/todo/kiwisdr-narrow-mode.md.

#include <dsp/types.h>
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
