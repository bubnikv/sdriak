// KiwiMonoToIq: mono USB audio from a KiwiSDR to a complex window. Offline.
// A real tone at audio frequency f must come out at f − 2 500 Hz with its own
// amplitude; its mirror and anything beyond ±2.6 kHz must be gone.
#include <utils/proto/kiwisdr_narrow.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <stdexcept>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {
    constexpr double kPi = 3.14159265358979323846;

    void require(bool cond, const std::string& what) {
        if (!cond) { throw std::runtime_error(what); }
    }

    std::vector<float> tone(double fs, double hz, double amplitude, int n) {
        std::vector<float> x((size_t)n);
        for (int i = 0; i < n; i++) { x[(size_t)i] = (float)(amplitude * std::cos(2.0 * kPi * hz * i / fs + 0.3)); }
        return x;
    }

    // Complex amplitude of the output at hz, over the last 2 s (a whole
    // number of cycles for whole-Hz frequencies, so no leakage).
    double amplitudeAt(const std::vector<dsp::complex_t>& y, double fs, double hz) {
        const int n = (int)(2.0 * fs);
        const int start = (int)y.size() - n;
        std::complex<double> acc = 0.0;
        for (int i = start; i < (int)y.size(); i++) {
            acc += std::complex<double>(y[(size_t)i].re, y[(size_t)i].im) * std::polar(1.0, -2.0 * kPi * hz * i / fs);
        }
        return std::abs(acc) / n;
    }

    double db(double a) { return 20.0 * std::log10(a + 1e-30); }

    std::vector<dsp::complex_t> convert(double fs, const std::vector<float>& x, int chunk) {
        KiwiMonoToIq c(fs);
        std::vector<dsp::complex_t> y(x.size());
        for (size_t i = 0; i < x.size(); i += (size_t)chunk) {
            const int n = (int)std::min<size_t>((size_t)chunk, x.size() - i);
            c.process(&x[i], n, &y[i]);
        }
        return y;
    }

    void toneResponse() {
        for (double fs : { 12000.0, 20250.0 }) {
            const int n = (int)(3.0 * fs);
            const std::string at = " at " + std::to_string((int)fs) + " S/s";
            // In the middle: right place, right amplitude, mirror gone.
            auto y = convert(fs, tone(fs, 1700, 0.5, n), 512);
            const double main = amplitudeAt(y, fs, 1700 - KiwiMonoToIq::kCentreHz);
            require(std::fabs(db(main / 0.5)) < 0.1, "1 700 Hz keeps its amplitude" + at + ": " + std::to_string(db(main / 0.5)) + " dB");
            const double mirror = amplitudeAt(y, fs, -1700 - KiwiMonoToIq::kCentreHz);
            require(db(mirror / main) < -60.0, "mirror at -4 200 Hz down " + std::to_string(-db(mirror / main)) + " dB" + at);
            // The edges of the 100 .. 4 900 Hz passband still pass.
            for (double hz : { 200.0, 4800.0 }) {
                y = convert(fs, tone(fs, hz, 0.5, n), 512);
                const double a = amplitudeAt(y, fs, hz - KiwiMonoToIq::kCentreHz);
                require(std::fabs(db(a / 0.5)) < 0.5, std::to_string((int)hz) + " Hz within 0.5 dB" + at + ": " + std::to_string(db(a / 0.5)) + " dB");
            }
            // Beyond the window (5 200 Hz audio is +2 700 Hz): gone.
            y = convert(fs, tone(fs, 5200, 0.5, n), 512);
            const double out = amplitudeAt(y, fs, 5200 - KiwiMonoToIq::kCentreHz);
            require(db(out / 0.5) < -60.0, "5 200 Hz down " + std::to_string(-db(out / 0.5)) + " dB" + at);
        }
    }

    void chunkingAndReset() {
        const double fs = 12000.0;
        const auto x = tone(fs, 1234, 0.25, 6000);
        const auto whole = convert(fs, x, (int)x.size());
        const auto packets = convert(fs, x, 512);
        const auto odd = convert(fs, x, 37);
        double worst = 0.0;
        for (size_t i = 0; i < x.size(); i++) {
            worst = std::max({ worst, (double)std::fabs(whole[i].re - packets[i].re), (double)std::fabs(whole[i].im - odd[i].im) });
        }
        require(worst < 1e-5, "packet size does not change the output, worst " + std::to_string(worst));

        KiwiMonoToIq c(fs);
        std::vector<dsp::complex_t> y(x.size());
        c.process(x.data(), (int)x.size(), y.data());
        c.reset();
        const std::vector<float> zeros(600, 0.0f);
        std::vector<dsp::complex_t> z(zeros.size());
        c.process(zeros.data(), (int)zeros.size(), z.data());
        for (const auto& v : z) { require(v.re == 0.0f && v.im == 0.0f, "reset forgets the history"); }
        require(c.delay() > 0 && c.delay() < 200, "filter delay " + std::to_string(c.delay()) + " samples");
    }

    std::vector<float> noise(double rms, int n, unsigned seed, double carrierAmp = 0.0, double carrierHz = 1500.0) {
        std::mt19937 rng(seed);
        std::normal_distribution<double> g(0.0, rms);
        std::vector<float> x((size_t)n);
        for (int i = 0; i < n; i++) { x[(size_t)i] = (float)(g(rng) + carrierAmp * std::cos(2.0 * kPi * carrierHz * i / 12000.0)); }
        return x;
    }

    void noiseFloor() {
        // Median over many packets of the per-packet estimate.
        auto estimate = [](double rms, double carrier) {
            std::vector<double> e;
            for (unsigned k = 0; k < 60; k++) {
                const auto x = noise(rms, 512, k + 1, carrier);
                e.push_back(kiwiNoiseFloorLsb(x.data(), 512, 12000.0));
            }
            std::nth_element(e.begin(), e.begin() + e.size() / 2, e.end());
            return e[e.size() / 2];
        };
        for (double rms : { 3.0, 20.0, 200.0 }) {
            const double a = estimate(rms, 0.0);
            require(std::fabs(db(a / rms)) < 1.5, "noise of " + std::to_string((int)rms) + " LSB reads " + std::to_string(a));
        }
        const double withCarrier = estimate(20.0, 20.0 * 1000.0);   // a carrier 60 dB over the noise
        require(std::fabs(db(withCarrier / 20.0)) < 2.0, "a strong carrier leaves the floor alone: " + std::to_string(withCarrier));
    }

    void rangeKeeper() {
        const double fs = 12000.0;
        auto feed = [&](KiwiNarrowGain& g, double rms, double seconds, unsigned seed, double carrier = 0.0) {
            int got = -1;
            const int packets = (int)(seconds * fs / 512);
            for (int k = 0; k < packets && got < 0; k++) {
                const auto x = noise(rms, 512, seed + (unsigned)k, carrier);
                got = g.observe(x.data(), 512, kiwiNoiseFloorLsb(x.data(), 512, fs));
            }
            return got;
        };
        {
            KiwiNarrowGain g(30, fs);
            require(feed(g, 200.0, 1.5, 1) < 0, "no decision before the window is full");
            require(feed(g, 200.0, 2.0, 100) == 24, "noise over 50 LSB lowers the gain by 6 dB");
            require(g.pending() && feed(g, 200.0, 3.0, 200) < 0, "nothing more while a step is pending");
            g.stepDone();
            require(feed(g, 200.0, 8.0, 300) < 0, "the hold-off after a step");
            require(feed(g, 200.0, 4.0, 400) == 18, "and again after it");
        }
        {
            KiwiNarrowGain g(30, fs);
            require(feed(g, 2.0, 3.0, 500) == 36, "noise under 5 LSB raises the gain");
        }
        {
            KiwiNarrowGain g(30, fs);
            require(feed(g, 20.0, 3.0, 600) < 0, "20 LSB is left alone");
            require(feed(g, 20.0, 0.2, 700, 31000.0) == 24, "near full scale lowers the gain at once");
        }
        {
            KiwiNarrowGain g(KiwiNarrowGain::kMinGainDb, fs);
            require(feed(g, 200.0, 3.0, 800) < 0, "no step below the minimum gain");
        }
    }

    void gainArgument() {
        const double fs = 12000.0;
        const auto x = tone(fs, 3000, 0.1, (int)(3 * fs));
        KiwiMonoToIq c(fs);
        std::vector<dsp::complex_t> y(x.size());
        c.process(x.data(), (int)x.size(), y.data(), 4.0f);
        const double a = amplitudeAt(y, fs, 3000 - KiwiMonoToIq::kCentreHz);
        require(std::fabs(db(a / 0.4)) < 0.1, "gain scales the output: " + std::to_string(db(a / 0.4)) + " dB");
    }
}

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
        { "tone response, mirror and stopband", toneResponse },
        { "packet size and reset", chunkingAndReset },
        { "gain argument", gainArgument },
        { "noise floor estimate", noiseFloor },
        { "gain range-keeper", rangeKeeper },
    };
    int failed = 0;
    for (const auto& [name, fn] : tests) {
        try {
            fn();
            std::printf("PASS %s\n", name);
        }
        catch (const std::exception& e) {
            std::printf("FAIL %s: %s\n", name, e.what());
            failed++;
        }
    }
    return failed ? 1 : 0;
}
