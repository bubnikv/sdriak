// One NaN or infinite sample may spoil its block, never the blocks after it.
#include "test_support.h"

#include <dsp/correction/dc_blocker.h>
#include <dsp/filter/deephasis.h>
#include <dsp/loop/agc.h>
#include <dsp/loop/fast_agc.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace {

using test_support::expect;

bool isFinite(float v) { return std::isfinite(v); }
bool isFinite(dsp::complex_t v) { return std::isfinite(v.re) && std::isfinite(v.im); }
bool isFinite(dsp::stereo_t v) { return std::isfinite(v.l) && std::isfinite(v.r); }

template <class T, class Process>
void expectRecovery(T good, T bad, Process process, const char* message) {
    std::vector<T> block(1000, good);
    block[10] = bad;
    process((int)block.size(), block.data());
    std::fill(block.begin(), block.end(), good);
    process((int)block.size(), block.data());
    expect(std::all_of(block.begin(), block.end(), [](T v) { return isFinite(v); }), message);
}

void testFeedbackBlocksRecover() {
    dsp::stream<float> mono;
    dsp::stream<dsp::complex_t> iq;
    dsp::stream<dsp::stereo_t> stereo;
    for (float bad : { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity() }) {
        dsp::loop::AGC<float> agc(1.0, 50.0 / 48000.0, 5.0 / 48000.0, 10e6, 10.0, INFINITY);
        expectRecovery(0.1f, bad, [&](int n, float* v) { agc.process(n, v, v); }, "AGC kept a non-finite gain");

        dsp::correction::DCBlocker<float> dcAudio(&mono, 0.001);
        expectRecovery(0.1f, bad, [&](int n, float* v) { dcAudio.process(n, v, v); }, "DCBlocker kept a non-finite offset");

        dsp::correction::DCBlocker<dsp::complex_t> dcIq(&iq, 0.001);
        expectRecovery(dsp::complex_t{ 0.1f, 0.1f }, dsp::complex_t{ 0.1f, bad },
                       [&](int n, dsp::complex_t* v) { dcIq.process(n, v, v); }, "complex DCBlocker kept a non-finite offset");

        dsp::filter::Deemphasis<dsp::stereo_t> deemphasis;
        deemphasis.init(&stereo, 50e-6, 48000.0);
        expectRecovery(dsp::stereo_t{ 0.1f, 0.1f }, dsp::stereo_t{ bad, 0.1f },
                       [&](int n, dsp::stereo_t* v) { deemphasis.process(n, v, v); }, "Deemphasis kept a non-finite output");

        dsp::loop::FastAGC<float> fast(1.0, 1e6, 0.01);
        expectRecovery(0.5f, bad, [&](int n, float* v) { fast.process(n, v, v); }, "FastAGC kept a non-finite gain");

        dsp::loop::FastAGC<dsp::complex_t> fastIq(1.0, 1e6, 0.01);
        expectRecovery(dsp::complex_t{ 0.5f, 0.5f }, dsp::complex_t{ 0.5f, bad },
                       [&](int n, dsp::complex_t* v) { fastIq.process(n, v, v); }, "complex FastAGC kept a non-finite gain");
    }
}

// Finite, but above 1 / rate
void testFastAgcSurvivesALargeSample() {
    dsp::loop::FastAGC<float> agc(1.0, 1e6, 0.1);
    std::vector<float> samples(5000, 0.1f);
    std::fill(samples.begin() + 100, samples.begin() + 120, 20.0f);
    agc.process((int)samples.size(), samples.data(), samples.data());
    expect(std::fabs(samples.back() - 1.0f) < 0.01f, "FastAGC did not settle after a large sample");
}

} // namespace

int main() {
    return test_support::run("non_finite_sample_tests", [] {
        testFeedbackBlocksRecover();
        testFastAgcSurvivesALargeSample();
    });
}
