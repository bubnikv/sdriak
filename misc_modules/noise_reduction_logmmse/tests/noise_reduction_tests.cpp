#include "test_support.h"

#include "Datablock_Read.h"
#include "af_nr.h"
#include "logmmse.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using test_support::expect;

// Uniform in -1..1
class Noise {
public:
    float operator()() {
        m_state = m_state * 1103515245u + 12345u;
        return ((m_state >> 16) & 32767) / 16384.0f - 1.0f;
    }

private:
    uint32_t m_state = 1;
};

// ---------------------------------------------------------------------------
// Audio NR2 (OMLSA-MCRA)
// ---------------------------------------------------------------------------

// Voice-like: harmonics of a gliding pitch, three syllables a second
class Voice {
public:
    double operator()() {
        const double x = m_time++ / 48000.0;
        m_phase += 2 * M_PI * (160 + 40 * std::sin(2 * M_PI * 0.7 * x)) / 48000.0;
        const double envelope = std::pow(0.5 * (1 + std::sin(2 * M_PI * 3 * x)), 2);
        double sum = 0;
        for (int h = 1; h <= 15; h++) { sum += std::sin(h * m_phase) / h; }
        return 8000 * envelope * sum;
    }

private:
    double m_phase = 0;
    long long m_time = 0;
};

// Output SNR in dB over `seconds`, after `skip` seconds
double omlsaOutputSnr(Datablock_Read& nr, Voice& voice, Noise& noise, double noiseAmplitude, int seconds, int skip) {
    constexpr int block = 4608;
    std::vector<short> in(block), out(3 * block);
    std::vector<double> clean;
    double signal = 0, error = 0;
    size_t position = 0;
    while (clean.size() < (size_t)seconds * 48000) {
        for (short& v : in) {
            clean.push_back(voice());
            v = (short)std::lrint(clean.back() + noiseAmplitude * noise());
        }
        int count = 0;
        expect(nr.Data_procese(in.data(), out.data(), block, count) >= 0, "NR2 reported an error");
        for (int i = 0; i < count; i++, position++) {
            if (position < (size_t)skip * 48000) { continue; }
            const double e = out[i] - clean[position];
            signal += clean[position] * clean[position];
            error += e * e;
        }
    }
    return 10 * std::log10(signal / error);
}

void testOmlsaReducesNoise() {
    for (const auto& [amplitude, minimum] : std::vector<std::pair<double, double>>{ { 3000, 17.3 }, { 1000, 24.5 }, { 100, 29.0 } }) {
        Datablock_Read nr(48000, 10000);
        Voice voice;
        Noise noise;
        const double snr = omlsaOutputSnr(nr, voice, noise, amplitude, 8, 2);
        if (snr < minimum) { std::cerr << "noise " << amplitude << ": output SNR " << snr << " dB\n"; }
        expect(snr >= minimum, "NR2 output SNR is too low");
    }
}

// The frame counter passes 32768 after six minutes.
void testOmlsaRunsForHours() {
    Datablock_Read nr(48000, 10000);
    Voice voice;
    Noise noise;
    const double before = omlsaOutputSnr(nr, voice, noise, 1000, 6, 2);
    nr.m_blockInd = 32760;
    Voice next;
    // The carried-over samples shift the output, so compare the level only.
    std::vector<short> in(4608), out(3 * 4608);
    double inPower = 0, outPower = 0;
    for (int b = 0; b < 40; b++) {
        for (short& v : in) { const double s = next(); inPower += s * s; v = (short)std::lrint(s + 1000 * noise()); }
        int count = 0;
        nr.Data_procese(in.data(), out.data(), (int)in.size(), count);
        for (int i = 0; i < count; i++) { outPower += (double)out[i] * out[i]; }
    }
    expect(before > 18.0 && std::fabs(10 * std::log10(outPower / inPower)) < 1.0, "NR2 lost the signal after 32768 frames");
}

// Overlapping frames of a full-scale signal add up to slightly more than full scale.
void testOmlsaLimitsFullScale() {
    Datablock_Read nr(48000, 10000);
    std::vector<short> in(4608), out(3 * 4608);
    long long time = 0;
    int previous = 0, largestStep = 0, peak = 0;
    for (int b = 0; b < 60; b++) {
        for (short& v : in) {
            v = b < 10 ? 0 : (short)std::lrint(32767 * std::sin(2 * M_PI * 1000 * time / 48000.0));
            time++;
        }
        int count = 0;
        expect(nr.Data_procese(in.data(), out.data(), (int)in.size(), count) >= 0, "NR2 reported an error");
        for (int i = 0; i < count; i++) {
            largestStep = std::max(largestStep, std::abs(out[i] - previous));
            peak = std::max<int>(peak, out[i]);
            previous = out[i];
        }
    }
    expect(peak > 32000, "NR2 attenuated a full-scale tone");
    // The tone itself moves by at most 4300 per sample.
    expect(largestStep < 10000, "NR2 wrapped a full-scale tone around");
}

// ---------------------------------------------------------------------------
// Baseband NR (LogMMSE)
// ---------------------------------------------------------------------------

// E1(x), by its series below 1 and its continued fraction above
double expint(double x) {
    if (x <= 1) {
        double sum = -0.57721566490153286 - std::log(x), term = 1;
        for (int k = 1; k < 40; k++) {
            term *= -x / k;
            sum -= term / k;
        }
        return sum;
    }
    double f = 0;
    for (int k = 200; k > 0; k--) { f = k / (1 + k / (x + f)); }
    return std::exp(-x) / (x + f);
}

void testGainMatchesTheFormula() {
    const float aa = 0.98f;
    for (double gamma = 1e-6; gamma < 40; gamma *= 1.3) {
        for (double prior = 0.01; prior < 1e5; prior *= 3) {
            const float mag = (float)std::sqrt(gamma), invNoise = 1;
            float prev = (float)prior, gain = 0;
            dsp::math::logmmseGain(1, &mag, &invNoise, &prev, aa, 0.0031622776f, false, &gain);
            const double g = (double)mag * mag;
            const double ksi = std::max<double>((double)aa * (float)prior + (1.0 - aa) * std::max(g - 1, 0.0), 0.0031622776);
            const double a = ksi / (1 + ksi);
            const double reference = a * std::exp(0.5 * expint(a * g));
            expect(std::fabs(gain / reference - 1) < 5e-5, "LogMMSE gain is off its formula");
        }
    }
}

// Output over input power in dB in every second of white noise. The gain of 4
// is the one IFNRLogMMSE applies.
template <class Input>
std::vector<double> basebandGain(int seconds, Input input) {
    using namespace dsp::arrays;
    using dsp::logmmse::LogMMSE;
    constexpr int rate = 48000, block = rate / 50;
    LogMMSE::SavedParamsC params;
    ComplexArray pending;
    std::vector<double> in(seconds), out(seconds), result;
    for (int b = 0; b < 50 * seconds; b++) {
        for (int i = 0; i < block; i++) {
            const dsp::complex_t v = input(b * block + i);
            pending.push_back(v);
            if (std::isfinite(v.re)) { in[b / 50] += v.re * v.re + v.im * v.im; }
        }
        if (params.Xk_prev.empty()) {
            if (pending.size() < rate / 100 * 28) { continue; }
            LogMMSE::logmmse_sample(pending, rate, &params, 12);
        }
        const ComplexArray r = LogMMSE::logmmse_all(pending, &params);
        pending.erase(pending.begin(), pending.begin() + r.size());
        for (const dsp::complex_t& v : r) { out[b / 50] += 16.0 * (v.re * v.re + v.im * v.im); }
    }
    for (int s = 0; s < seconds; s++) { result.push_back(10 * std::log10(out[s] / in[s])); }
    return result;
}

void testBasebandSurvivesSilence() {
    Noise noise;
    const auto gain = basebandGain(6, [&](int i) {
        const float a = (i < 2 * 48000) ? 0.0f : 0.01f;
        return dsp::complex_t{ a * noise(), a * noise() };
    });
    expect(std::isfinite(gain[3]) && gain[5] < -3.0, "Baseband NR did not recover from digital silence");
}

void testCalibrationSkipsInvalidFrames() {
    using dsp::arrays::ComplexArray;
    using dsp::logmmse::LogMMSE;
    constexpr int rate = 48000;
    constexpr int frame = rate / 50;
    Noise noise;
    ComplexArray input(3 * frame);
    for (auto& sample : input) { sample = { 0.01f * noise(), 0.01f * noise() }; }
    input[frame + 5].re = std::numeric_limits<float>::quiet_NaN();
    input[2 * frame + 5].im = std::numeric_limits<float>::infinity();

    LogMMSE::SavedParamsC reference, params;
    LogMMSE::logmmse_sample(input, rate, &reference, 1);
    LogMMSE::logmmse_sample(input, rate, &params, 3);
    expect(params.noise_history.size() == 1, "Calibration kept an invalid frame in its noise history");
    const auto samePower = [](float actual, float expected) {
        return std::isfinite(actual) && std::fabs(actual - expected) <= 1e-5f * expected;
    };
    expect(std::equal(params.noise_mu2.begin(), params.noise_mu2.end(),
                      reference.noise_mu2.begin(), reference.noise_mu2.end(), samePower),
           "Invalid calibration frames changed the noise estimate");

    input[5].re = std::numeric_limits<float>::quiet_NaN();
    LogMMSE::logmmse_sample(input, rate, &params, 3);
    expect(params.noise_history.empty(), "Calibration kept an invalid noise history");
    expect(std::all_of(params.noise_mu2.begin(), params.noise_mu2.end(), [](float power) { return power == 0.0f; }),
           "Calibration without any valid frame did not start with zero noise power");
}

// A noise step after a NaN: the estimate still has to follow.
void testBasebandSurvivesNaN() {
    Noise noise;
    const auto gain = basebandGain(9, [&](int i) {
        const float a = (i < 5 * 48000) ? 0.01f : 0.1f;
        dsp::complex_t v{ a * noise(), a * noise() };
        if (i == 4 * 48000 + 5) { v.re = std::numeric_limits<float>::quiet_NaN(); }
        return v;
    });
    expect(gain[8] < -3.0, "Baseband NR lost its noise estimate after a NaN");
}

} // namespace

// The whole Audio NR2 block of the radio, which scales float audio to integers.
void testAudioSurvivesInvalidSamples() {
    dsp::AFNR_OMLSA_MCRA nr;
    nr.allowed = true;
    constexpr int kBlock = 4096;
    std::vector<dsp::stereo_t> in(kBlock), out(4 * kBlock);
    const float invalid[] = { INFINITY, -INFINITY, NAN, std::numeric_limits<float>::max() };
    for (int block = 0; block < 40; block++) {
        for (int i = 0; i < kBlock; i++) {
            const float value = 0.3f * std::sin(0.05f * (block * kBlock + i));
            in[i] = { value, value };
        }
        if (block >= 10 && block < 14) { in[1000].l = invalid[block - 10]; }
        int wrote = 0;
        nr.process(in.data(), kBlock, out.data(), wrote, (int)out.size());
        float peak = 0.0f;
        for (int i = 0; i < wrote; i++) {
            expect(std::isfinite(out[i].l) && std::isfinite(out[i].r), "Audio NR2 spread an invalid sample");
            peak = std::max(peak, std::fabs(out[i].l));
        }
        if (block >= 30) { expect(peak < 1.0f, "Audio NR2 did not recover from an invalid sample"); }
    }
    expect(!nr.failed, "Audio NR2 gave up");
}

// The denoiser holds audio back over a block. A huge or a loud sample must not
// change the audio before it, nor silence what follows.
void testAudioSurvivesHugeSamples() {
    constexpr int kBlock = 4608;
    constexpr int kSpikeBlock = 20;
    constexpr int kSpike = (kSpikeBlock + 1) * kBlock - 1;
    const auto denoise = [=](float spike) {
        dsp::AFNR_OMLSA_MCRA nr;
        nr.allowed = true;
        std::vector<dsp::stereo_t> in(kBlock), out(4 * kBlock);
        std::vector<float> all;
        for (int block = 0; block < 40; block++) {
            for (int i = 0; i < kBlock; i++) {
                const int t = block * kBlock + i;
                // Silence first, so that the tone is not taken for noise.
                const float value = block < kSpikeBlock - 1 ? 0.0f : 0.7f * std::sin(0.05f * t);
                in[i] = { value, value };
                if (t == kSpike && spike != 0.0f) { in[i].l = spike; }
            }
            int wrote = 0;
            nr.process(in.data(), kBlock, out.data(), wrote, (int)out.size());
            for (int i = 0; i < wrote; i++) { all.push_back(out[i].l); }
        }
        return all;
    };
    // The output has no delay beyond its frames of 1024 samples.
    constexpr int kFrame = 1024;
    const auto peak = [](const std::vector<float>& audio, int from, int to) {
        float result = 0.0f;
        for (int i = from; i < to; i++) { result = std::max(result, std::fabs(audio[i])); }
        return result;
    };
    const auto control = denoise(0.0f);
    expect(peak(control, kSpike - 2 * kFrame, kSpike - kFrame) > 0.5f, "Audio NR2 removed the tone of the control run");
    for (const float spike : { 2.0f, 1000.0f, -1000.0f, std::numeric_limits<float>::max() }) {
        const auto audio = denoise(spike);
        expect(audio.size() == control.size(), "a loud sample changed the length of the output");
        for (int i = 0; i < kSpike - kFrame; i++) {
            expect(std::fabs(audio[i] - control[i]) < 1e-3f, "a loud sample changed the audio before it");
        }
        expect(peak(audio, 0, (int)audio.size()) < 5.0f, "Audio NR2 amplified a loud sample");
        expect(peak(audio, kSpike + 4 * kBlock, kSpike + 5 * kBlock) > 0.1f * peak(control, kSpike + 4 * kBlock, kSpike + 5 * kBlock),
               "Audio NR2 is silent after a loud sample");
    }
}

// Quiet audio through the conversion to fixed point: it must come out like the
// same audio at a level where the conversion does not matter.
void testAudioKeepsQuietSignals() {
    const auto denoise = [](float level) {
        dsp::AFNR_OMLSA_MCRA nr;
        nr.allowed = true;
        Voice voice;
        Noise noise;
        std::vector<dsp::stereo_t> in(4608), out(4 * in.size());
        std::vector<float> all;
        for (int block = 0; block < 40; block++) {
            for (auto& sample : in) { sample.l = sample.r = level * ((float)voice() / 16000.0f + 0.03f * noise()); }
            int wrote = 0;
            nr.process(in.data(), (int)in.size(), out.data(), wrote, (int)out.size());
            for (int i = 0; i < wrote; i++) { all.push_back(out[i].l / level); }
        }
        return all;
    };
    const auto normal = denoise(1.0f);
    const auto quiet = denoise(0.001f);
    expect(normal.size() == quiet.size(), "the level changed the length of the output");
    double signal = 0.0, error = 0.0;
    for (size_t i = 0; i < normal.size(); i++) {
        signal += normal[i] * normal[i];
        error += (quiet[i] - normal[i]) * (quiet[i] - normal[i]);
    }
    const double snr = 10.0 * std::log10(signal / error);
    // 16.5 dB; 12.9 dB if the fraction is cut off.
    expect(snr > 14.7, ("Audio NR2 distorts quiet audio: SNR " + std::to_string(snr) + " dB").c_str());
}

void testAudioPeakMeter() {
    for (const int rate : { 16000, 24000, 48000, 192000 }) { // smaller blocks below 23 kHz
        dsp::AFNR_OMLSA_MCRA nr;
        nr.allowed = true;
        nr.setAudioSampleRate(rate);
        std::vector<dsp::stereo_t> in(256, dsp::stereo_t{ 0.0f, 0.0f }), out(32768);
        int wrote = 0;
        in[0] = { 1.0f, 1.0f };
        double seconds = 0.0;
        const auto feed = [&] {
            nr.process(in.data(), (int)in.size(), out.data(), wrote, (int)out.size());
            in[0] = { 0.0f, 0.0f };
            seconds += (double)in.size() / rate;
        };
        while (nr.recentPeak == 0.0f && seconds < 1.0) { feed(); }
        expect(std::fabs(nr.recentPeak - 1.0f) < 1e-3f, "the peak meter missed full scale");
        seconds = 0.0;
        while (nr.recentPeak > 1.0f / 3.0f && seconds < 10.0) { feed(); }
        const double block = (double)(nr.omlsa_mcra.blockSize() + (int)in.size()) / rate;
        expect(std::fabs(seconds - 3.0) <= block, ("the peak meter falls in " + std::to_string(seconds) + " s at " + std::to_string(rate) + " Hz").c_str());
    }
}

int main() {
    return test_support::run("noise_reduction_tests", [] {
        testOmlsaReducesNoise();
        testOmlsaRunsForHours();
        testOmlsaLimitsFullScale();
        testGainMatchesTheFormula();
        testBasebandSurvivesSilence();
        testCalibrationSkipsInvalidFrames();
        testBasebandSurvivesNaN();
        testAudioSurvivesHugeSamples();
        testAudioKeepsQuietSignals();
        testAudioPeakMeter();
        testAudioSurvivesInvalidSamples();
    });
}
