#include "kiwisdr_narrow.h"

#include <algorithm>
#include <cmath>
#include <complex>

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

double kiwiNoiseFloorLsb(const float* lsb, int n, double sampleRate) {
    if (n < 64 || (n & (n - 1))) { return 0.0; }
    std::vector<std::complex<double>> x((size_t)n);
    double windowPower = 0.0;
    for (int i = 0; i < n; i++) {
        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * i / n);
        windowPower += w * w;
        x[(size_t)i] = lsb[i] * w;
    }
    // Iterative radix-2 FFT.
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) { j ^= bit; }
        j ^= bit;
        if (i < j) { std::swap(x[(size_t)i], x[(size_t)j]); }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const std::complex<double> step = std::polar(1.0, -2.0 * kPi / len);
        for (int i = 0; i < n; i += len) {
            std::complex<double> w = 1.0;
            for (int k = 0; k < len / 2; k++, w *= step) {
                const auto u = x[(size_t)(i + k)], v = x[(size_t)(i + k + len / 2)] * w;
                x[(size_t)(i + k)] = u + v;
                x[(size_t)(i + k + len / 2)] = u - v;
            }
        }
    }
    const int lo = std::max(1, (int)std::ceil(KiwiMonoToIq::kLowCutHz / sampleRate * n));
    const int hi = std::min(n / 2 - 1, (int)std::floor(KiwiMonoToIq::kHighCutHz / sampleRate * n));
    if (hi - lo < 8) { return 0.0; }
    std::vector<double> p;
    for (int k = lo; k <= hi; k++) { p.push_back(std::norm(x[(size_t)k])); }
    const size_t q = p.size() / 5;
    std::nth_element(p.begin(), p.begin() + q, p.end());
    // A bin's power is exponential with mean s^2 * sum(w^2); its 20th
    // percentile is -ln(0.8) of the mean.
    return std::sqrt(p[q] / (-std::log(0.8) * windowPower));
}

KiwiNarrowGain::KiwiNarrowGain(int gainDb, double sampleRate)
    : m_gainDb(gainDb), m_sampleRate(sampleRate), m_sinceStep(kHoldSeconds * sampleRate) {}

int KiwiNarrowGain::request(int gainDb) {
    gainDb = std::clamp(gainDb, kMinGainDb, kMaxGainDb);
    if (gainDb == m_gainDb) { return -1; }
    m_gainDb = gainDb;
    m_pending = true;
    return gainDb;
}

int KiwiNarrowGain::observe(const float* lsb, int n, double floorLsb) {
    if (n <= 0 || m_pending) { return -1; }
    double peak = 0.0;
    for (int i = 0; i < n; i++) { peak = std::max(peak, (double)std::fabs(lsb[i])); }
    if (peak > kNearFullScale) { return request(m_gainDb - kStepDb); }

    m_sinceStep += n;
    m_window.emplace_back((double)n, 20.0 * std::log10(std::max(floorLsb, 1e-3)));
    m_peaks.push_back(peak);
    m_windowSamples += n;
    while (m_windowSamples - m_window.front().first >= kWindowSeconds * m_sampleRate) {
        m_windowSamples -= m_window.front().first;
        m_window.pop_front();
        m_peaks.pop_front();
    }
    if (m_windowSamples < kWindowSeconds * m_sampleRate * 0.9 || m_sinceStep < kHoldSeconds * m_sampleRate) { return -1; }
    std::vector<double> floors;
    for (const auto& w : m_window) { floors.push_back(w.second); }
    std::nth_element(floors.begin(), floors.begin() + floors.size() / 2, floors.end());
    const double medianDb = floors[floors.size() / 2];
    const double windowPeak = *std::max_element(m_peaks.begin(), m_peaks.end());
    if (medianDb > 20.0 * std::log10(kHighLsb)) { return request(m_gainDb - kStepDb); }
    if (medianDb < 20.0 * std::log10(kLowLsb) && windowPeak * 2.0 < kNearFullScale) { return request(m_gainDb + kStepDb); }
    return -1;
}

void KiwiNarrowGain::stepDone() {
    m_pending = false;
    m_sinceStep = 0.0;
    m_window.clear();
    m_peaks.clear();
    m_windowSamples = 0.0;
}
