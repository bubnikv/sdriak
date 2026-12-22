#include "kiwisdr_narrow.h"

#include <cmath>

#include <dsp/taps/low_pass.h>

namespace {
    // Passband to ±2 350 Hz, stopband from ±2 600 Hz. The shifted audio spans
    // −2 400 … +2 400 Hz; its mirror starts at −5 000 Hz, deep in the stopband.
    constexpr double kStopHz = 2600.0;
    constexpr double kPi = 3.14159265358979323846;
}

KiwiMonoToIq::KiwiMonoToIq(double sampleRate) : m_sampleRate(sampleRate) {
    const double transition = kStopHz - kHalfWidthHz;
    const auto taps = dsp::taps::lowPass((kHalfWidthHz + kStopHz) / 2.0, transition, sampleRate, true);
    m_taps.assign(taps.taps(), taps.taps() + taps.size());
    // Unity gain at DC, then x2: a real tone puts half its power in each
    // sideband, and the converter keeps one.
    double sum = 0.0;
    for (float t : m_taps) { sum += t; }
    for (float& t : m_taps) { t = (float)(2.0 * t / sum); }
    m_phaseStep = -2.0 * kPi * kCentreHz / sampleRate;
    reset();
}

void KiwiMonoToIq::reset() {
    m_work.assign(m_taps.size() - 1, dsp::complex_t{ 0.0f, 0.0f });
    m_phase = 0.0;
}

void KiwiMonoToIq::process(const float* in, int n, dsp::complex_t* out, float gain) {
    if (n <= 0) { return; }
    const size_t history = m_taps.size() - 1;
    m_work.resize(history + (size_t)n);
    for (int i = 0; i < n; i++) {
        const float x = in[i] * gain;
        m_work[history + (size_t)i] = dsp::complex_t{ (float)(x * std::cos(m_phase)), (float)(x * std::sin(m_phase)) };
        m_phase += m_phaseStep;
        if (m_phase < -kPi) { m_phase += 2.0 * kPi; }
    }
    const size_t count = m_taps.size();
    for (int i = 0; i < n; i++) {
        const dsp::complex_t* w = &m_work[(size_t)i];
        float re = 0.0f, im = 0.0f;
        for (size_t k = 0; k < count; k++) {
            re += w[k].re * m_taps[count - 1 - k];
            im += w[k].im * m_taps[count - 1 - k];
        }
        out[i] = dsp::complex_t{ re, im };
    }
    // Keep the last (taps - 1) mixed samples for the next call.
    m_work.erase(m_work.begin(), m_work.begin() + n);
}
