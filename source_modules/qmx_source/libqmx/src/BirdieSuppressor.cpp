#include <qmx/BirdieSuppressor.h>

#include <algorithm>
#include <cmath>

#if defined(QMX_SUPPRESSOR_NO_SIMD)
#elif defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define QMX_SUPPRESSOR_SSE2
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(_M_ARM64)
#define QMX_SUPPRESSOR_NEON
#include <arm_neon.h>
#endif

namespace qmx {
    namespace {
        constexpr double kPi = 3.14159265358979323846;
        constexpr double kRef = 25e6;                               // TCXO
        constexpr double kMclk = kRef * 117.0 / 119.0;              // I2S master clock, 24.579832 MHz
        constexpr double kSupply = 168e6 / 1444.0;                  // 5V / 3.3V converter PWM
        constexpr int kRefHarmonics = 160;                          // LO harmonics mixing with 25 MHz harmonics
        constexpr int kMclkHarmonics = 40;
        constexpr int kSupplyHarmonics = 11;                         // odd only, see buildLines()
        constexpr double kMinFreq = 250.0;                          // closer to the LO the lines are too dense and the DC noise hides them
        constexpr double kMaxFreq = 23000.0;
        constexpr double kMinSpacing = 1.5;
        constexpr double kSignificance = 4.0;                       // sigma
        constexpr double kRidge = 3e-3;

        // Four floats at a time. MSVC does not vectorize these loops by itself.
#if defined(QMX_SUPPRESSOR_SSE2)
        using Vec = __m128;
        inline Vec load(const float* p) { return _mm_loadu_ps(p); }
        inline void store(float* p, Vec v) { _mm_storeu_ps(p, v); }
        inline Vec splat(float x) { return _mm_set1_ps(x); }
        inline Vec mul(Vec a, Vec b) { return _mm_mul_ps(a, b); }
        inline Vec mulAdd(Vec c, Vec a, Vec b) { return _mm_add_ps(c, _mm_mul_ps(a, b)); }  // c + a * b
        inline Vec mulSub(Vec c, Vec a, Vec b) { return _mm_sub_ps(c, _mm_mul_ps(a, b)); }  // c - a * b
#elif defined(QMX_SUPPRESSOR_NEON)
        using Vec = float32x4_t;
        inline Vec load(const float* p) { return vld1q_f32(p); }
        inline void store(float* p, Vec v) { vst1q_f32(p, v); }
        inline Vec splat(float x) { return vdupq_n_f32(x); }
        inline Vec mul(Vec a, Vec b) { return vmulq_f32(a, b); }
        inline Vec mulAdd(Vec c, Vec a, Vec b) { return vmlaq_f32(c, a, b); }
        inline Vec mulSub(Vec c, Vec a, Vec b) { return vmlsq_f32(c, a, b); }
#else
        struct Vec { float v[4]; };
        inline Vec load(const float* p) { return { { p[0], p[1], p[2], p[3] } }; }
        inline void store(float* p, Vec a) { for (int i = 0; i < 4; ++i) { p[i] = a.v[i]; } }
        inline Vec splat(float x) { return { { x, x, x, x } }; }
        inline Vec mul(Vec a, Vec b) { for (int i = 0; i < 4; ++i) { a.v[i] *= b.v[i]; } return a; }
        inline Vec mulAdd(Vec c, Vec a, Vec b) { for (int i = 0; i < 4; ++i) { c.v[i] += a.v[i] * b.v[i]; } return c; }
        inline Vec mulSub(Vec c, Vec a, Vec b) { for (int i = 0; i < 4; ++i) { c.v[i] -= a.v[i] * b.v[i]; } return c; }
#endif
        constexpr std::size_t kWidth = 4;

        // kVectors * kWidth consecutive phasors, advancing by as many samples.
        template <std::size_t kVectors>
        struct Oscillator {
            Vec re[kVectors], im[kVectors], stepRe, stepIm;

            template <class Rotation>
            Oscillator(double cycles, const Rotation& r) : stepRe(splat(r.stepRe)), stepIm(splat(r.stepIm)) {
                const Vec c = splat(float(std::cos(2.0 * kPi * cycles))), s = splat(float(std::sin(2.0 * kPi * cycles)));
                for (std::size_t k = 0; k < kVectors; ++k) {
                    const Vec x = load(r.re + k * kWidth), y = load(r.im + k * kWidth);
                    re[k] = mulSub(mul(x, c), y, s);
                    im[k] = mulAdd(mul(x, s), y, c);
                }
            }

            void advance(std::size_t k) {
                const Vec x = mulSub(mul(re[k], stepRe), im[k], stepIm);
                im[k] = mulAdd(mul(re[k], stepIm), im[k], stepRe);
                re[k] = x;
            }
        };

        // sum_{n=0}^{N-1} e^{j2pi n x}
        std::complex<double> geometric(double x, double N) {
            const double s = std::sin(kPi * x);
            const double mag = std::abs(s) < 1e-12 ? N : std::sin(kPi * N * x) / s;
            return std::polar(1.0, kPi * (N - 1.0) * x) * mag;
        }

        // sum of hann(n) e^{j2pi n x}
        std::complex<double> hannKernel(double x, double N) {
            return 0.5 * geometric(x, N) - 0.25 * (geometric(x + 1.0 / N, N) + geometric(x - 1.0 / N, N));
        }

        double distanceToMultiple(double f, double clock) { return f - std::round(f / clock) * clock; }
    }

    BirdieSuppressor::BirdieSuppressor() {
        const std::size_t n = kMaxLines + 1;
        lines.reserve(n);
        gram.resize(n * n);
        rhs.resize(n);
    }

    void BirdieSuppressor::setTimeConstant(double seconds) { tau = std::clamp(seconds, 0.3, 300.0); }

    void BirdieSuppressor::retune(const PllSetting& pll, double settleSeconds) {
        lines.clear();
        position = blockFill = 0;
        acquirePower = 0.0;
        if (!pll.valid()) {
            state = State::Bypass;
            return;
        }
        buildLines(pll.loHz());
        settle = std::size_t(std::max(0.0, settleSeconds) * kSampleRate);
        state = settle > 0 ? State::Settle : State::Acquire;
    }

    void BirdieSuppressor::addLine(double freq) {
        for (const double f : { freq, -freq }) {
            if (std::abs(f) < kMinFreq || std::abs(f) > kMaxFreq || full()) { continue; }
            const bool near = std::any_of(lines.begin(), lines.end(), [f](const Line& l) { return std::abs(l.freq - f) < kMinSpacing; });
            if (near) { continue; }
            pushLine(f);
        }
    }

    void BirdieSuppressor::pushLine(double freq) {
        Line l;
        l.freq = freq;
        const double w = 2.0 * kPi * freq / kSampleRate;
        for (std::size_t i = 0; i < kStep; ++i) {
            l.rotation.re[i] = float(std::cos(w * double(i)));
            l.rotation.im[i] = float(std::sin(w * double(i)));
        }
        l.rotation.stepRe = float(std::cos(w * double(kStep)));
        l.rotation.stepIm = float(std::sin(w * double(kStep)));
        lines.push_back(l);
    }

    // out[n] += amp * e^{j2pi(phase + n f)}, count rounded up to a multiple of kStep
    void BirdieSuppressor::addTone(Buffer& out, std::size_t count, const Line& line) {
        constexpr std::size_t kVectors = kStep / kWidth;
        Oscillator<kVectors> o(line.phase, line.rotation);
        const Vec ar = splat(float(line.amp.real())), ai = splat(float(line.amp.imag()));
        for (std::size_t n = 0; n < count; n += kStep) {
            for (std::size_t k = 0; k < kVectors; ++k) {
                float* re = out.re + n + k * kWidth;
                float* im = out.im + n + k * kWidth;
                store(re, mulSub(mulAdd(load(re), o.re[k], ar), o.im[k], ai));
                store(im, mulAdd(mulAdd(load(im), o.re[k], ai), o.im[k], ar));
                o.advance(k);
            }
        }
    }

    // sum of in[n] * e^{-j2pi(phase + n f)}, count rounded up to a multiple of kStep
    std::complex<double> BirdieSuppressor::correlate(const Buffer& in, std::size_t count, const Line& line) {
        constexpr std::size_t kVectors = kStep / kWidth;
        Oscillator<kVectors> o(line.phase, line.rotation);
        Vec sumRe[kVectors], sumIm[kVectors];
        for (std::size_t k = 0; k < kVectors; ++k) { sumRe[k] = sumIm[k] = splat(0.f); }
        for (std::size_t n = 0; n < count; n += kStep) {
            for (std::size_t k = 0; k < kVectors; ++k) {
                const Vec re = load(in.re + n + k * kWidth), im = load(in.im + n + k * kWidth);
                sumRe[k] = mulAdd(mulAdd(sumRe[k], re, o.re[k]), im, o.im[k]);
                sumIm[k] = mulSub(mulAdd(sumIm[k], im, o.re[k]), re, o.im[k]);
                o.advance(k);
            }
        }
        double re = 0.0, im = 0.0;
        for (std::size_t k = 0; k < kVectors; ++k) {
            float x[kWidth], y[kWidth];
            store(x, sumRe[k]);
            store(y, sumIm[k]);
            for (std::size_t i = 0; i < kWidth; ++i) { re += x[i]; im += y[i]; }
        }
        return { re, im };
    }

    // Frequencies of the birdies for this LO.
    //
    // The mixer is a switch, it also receives at the LO harmonics p * LO. A multiple k * F of an internal clock F close to
    // p * LO becomes an audio tone at |p * LO - k * F|. The strongest line of each family measured on one QMX
    // with a dummy load is given in dBFS.
    //
    // Both +f and -f are listed. A radio station gives a line on one side only, a birdie need not: most do
    // not arrive as an RF signal at the mixer input but probably disturb the switching of the mixer. The two sides have different
    // amplitudes and phases, which change with band, LO harmonic and antenna, therefore they are two independent lines here.
    // Listing a line does not mean subtracting it: that happens only while its tuned amplitude stands out of the noise
    // (updateSignificance()). Where one side is empty, that side is left alone.
    //
    // Not listed, thus never subtracted (addLine()):
    // - closer than 250 Hz to the LO: the lines are dense there and hidden by the noise around DC
    // - above 23 kHz: the edge of the audio passband, where lines fold back
    // - closer than 1.5 Hz to a line already listed: the two could not be told apart, one line follows their sum
    // - harmonics of 25 MHz mixed with multiples of MCLK / 4 (up to -88 dBFS), too many combinations to list,
    //   and tones that do not move with the LO
    //
    // The loops stop when the table is full. They must not stop at the first harmonic without a line: a later one
    // may be close to a clock multiple again, for example LO 14.2862 MHz has 25 MHz lines at p = 7, 14, 21 ... only.
    void BirdieSuppressor::buildLines(double lo) {
        // DC: offset of the ADC and leakage of the LO. Tracked only to keep it out of the other lines.
        pushLine(0.0);

        // 25 MHz reference of the synthesizer and of the CPU, up to -62 dBFS. Most likely it modulates the switching
        // edges of the LO through the shared supply. Even LO harmonics are as strong as the odd ones, so take all.
        // Both sides are practically always present, typically within 4 dB, sometimes more than 10 dB apart.
        for (int p = 1; p <= kRefHarmonics && !full(); ++p) { addLine(distanceToMultiple(p * lo, kRef)); }

        // I2S master clock of the ADC and DAC, up to -80 dBFS. It is not known where it enters, so take all LO harmonics.
        // Both sides are mostly present, typically 7 to 10 dB apart.
        for (int p = 1; p <= kMclkHarmonics && !full(); ++p) { addLine(distanceToMultiple(p * lo, kMclk)); }

        // Switching supplies, up to -90 dBFS. Their harmonics enter at the mixer input like a radio signal, and a
        // symmetric switch receives there at odd LO harmonics only: the even ones were within 6 dB of the noise.
        // Like a station, such a line is on one side: above the LO for p = 1, 5, 9, mirrored for p = 3, 7, 11, where
        // the I and Q of the harmonic rotate the other way. The other side is typically 20 to 30 dB weaker (I/Q
        // imbalance) and mostly lost in noise, but not always with the strongest lines, so list both.
        for (int p = 1; p <= kSupplyHarmonics && !full(); p += 2) { addLine(distanceToMultiple(p * lo, kSupply)); }
    }

    void BirdieSuppressor::process(Sample* samples, std::size_t count) {
        while (count > 0) {
            std::size_t n = count;
            switch (state) {
            case State::Bypass:
                return;
            case State::Settle:
                n = std::min(n, settle - position);
                position += n;
                if (position == settle) {
                    state = State::Acquire;
                    position = 0;
                }
                break;
            case State::Acquire:
                n = std::min(n, kBlock - blockFill);
                acquireChunk(samples, n);
                blockFill = (blockFill + n) % kBlock;
                position += n;
                if (position == kAcquire) { finishAcquire(); }
                break;
            case State::Track:
                n = std::min(n, kBlock - blockFill);
                trackChunk(samples, n);
                blockFill += n;
                position += n;
                if (blockFill == kBlock) {
                    updateAmplitudes();
                    blockFill = 0;
                }
                break;
            }
            samples += n;
            count -= n;
        }
    }

    void BirdieSuppressor::acquireChunk(const Sample* in, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * double(position + i) / double(kAcquire));
            residual.re[i] = in[i].real() * float(w);
            residual.im[i] = in[i].imag() * float(w);
            acquirePower += w * std::norm(in[i]);
        }
        correlateLines(count);
    }

    // Joint least squares of all lines over the acquisition window: normal equations, Cholesky decomposition.
    void BirdieSuppressor::finishAcquire() {
        const std::size_t n = lines.size();
        const double N = double(kAcquire), weight = 0.5 * N;
        auto G = [&](std::size_t i, std::size_t j) -> std::complex<double>& { return gram[i * n + j]; };
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t j = 0; j <= i; ++j) { G(i, j) = hannKernel((lines[j].freq - lines[i].freq) / kSampleRate, N); }
            G(i, i) += kRidge * weight;
            rhs[i] = lines[i].sum;
        }
        for (std::size_t j = 0; j < n; ++j) {
            double d = G(j, j).real();
            for (std::size_t k = 0; k < j; ++k) { d -= std::norm(G(j, k)); }
            d = std::sqrt(std::max(d, 1e-9 * weight));
            G(j, j) = d;
            for (std::size_t i = j + 1; i < n; ++i) {
                std::complex<double> s = G(i, j);
                for (std::size_t k = 0; k < j; ++k) { s -= G(i, k) * std::conj(G(j, k)); }
                G(i, j) = s / d;
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t k = 0; k < i; ++k) { rhs[i] -= G(i, k) * rhs[k]; }
            rhs[i] /= G(i, i).real();
        }
        for (std::size_t i = n; i-- > 0;) {
            for (std::size_t k = i + 1; k < n; ++k) { rhs[i] -= std::conj(G(k, i)) * rhs[k]; }
            rhs[i] /= G(i, i).real();
        }
        double explained = 0.0;
        for (std::size_t i = 0; i < n; ++i) { explained += (std::conj(rhs[i]) * lines[i].sum).real(); }
        const double noise = std::max((acquirePower - explained) / weight, 1e-14);
        // Phases have advanced by kAcquire samples while the amplitudes refer to the running phase: nothing to rotate.
        for (std::size_t i = 0; i < n; ++i) {
            lines[i].amp = rhs[i];
            lines[i].sum = 0.0;
            lines[i].noise = noise / double(kBlock);
        }
        updateSignificance();
        state = State::Track;
        blockFill = 0;
    }

    void BirdieSuppressor::trackChunk(Sample* io, std::size_t count) {
        const std::size_t padded = (count + kStep - 1) / kStep * kStep;
        for (Buffer* b : { &model, &rest }) {
            std::fill_n(b->re, padded, 0.f);
            std::fill_n(b->im, padded, 0.f);
        }
        for (const Line& l : lines) { addTone(l.significant ? model : rest, count, l); }
        for (std::size_t i = 0; i < count; ++i) {
            io[i] -= Sample(model.re[i], model.im[i]);
            residual.re[i] = io[i].real() - rest.re[i];
            residual.im[i] = io[i].imag() - rest.im[i];
        }
        correlateLines(count);
    }

    // Correlate the residual with every line and advance the phases.
    void BirdieSuppressor::correlateLines(std::size_t count) {
        for (std::size_t i = count; i % kStep != 0; ++i) { residual.re[i] = residual.im[i] = 0.f; }
        for (Line& l : lines) {
            l.sum += correlate(residual, count, l);
            l.phase = std::fmod(l.phase + l.freq / kSampleRate * double(count), 1.0);
        }
    }

    void BirdieSuppressor::updateAmplitudes() {
        const double elapsed = double(position) / kSampleRate, dt = double(kBlock) / kSampleRate;
        // 2 / t instead of 1 / t: samples of the old LO caught by the acquisition are forgotten as 1 / t^2.
        const double gain = dt * std::max(2.0 / elapsed, 1.0 / tau);
        for (std::size_t i = 0; i < lines.size(); ++i) {
            Line& l = lines[i];
            std::complex<double> c = l.sum / double(kBlock);
            l.sum = 0.0;
            const double power = std::norm(c);
            l.noise += 0.05 * (std::min(power, 9.0 * l.noise) - l.noise);
            // A strong signal close to the line may pull the estimate by a limited amount only.
            const double limit = 4.0 * std::sqrt(l.noise) + 0.5 * std::abs(l.amp), size = std::sqrt(power);
            if (size > limit) { c *= limit / size; }
            l.amp += (i == 0 ? std::max(gain, 0.05) : gain) * c;
        }
        updateSignificance();
    }

    void BirdieSuppressor::updateSignificance() {
        const double blocks = std::max(1.0, std::min(0.75 * double(position) / kSampleRate, tau) * kSampleRate / double(kBlock));
        for (std::size_t i = 1; i < lines.size(); ++i) {
            Line& l = lines[i];
            // Hysteresis, so that a line close to the limit does not switch on and off.
            const double sigma = l.significant ? 0.7 * kSignificance : kSignificance;
            l.significant = std::norm(l.amp) > sigma * sigma * l.noise / blocks;
        }
    }

    BirdieSuppressor::Stats BirdieSuppressor::stats() const {
        Stats s;
        s.active = state == State::Track;
        s.tracked = lines.empty() ? 0 : int(lines.size()) - 1;
        double power = 0.0;
        for (const Line& l : lines) {
            if (l.significant) {
                ++s.subtracted;
                power += std::norm(l.amp);
            }
        }
        if (power > 0.0) { s.removedDbfs = float(10.0 * std::log10(power)); }
        return s;
    }

    std::vector<double> BirdieSuppressor::lineFrequencies() const {
        std::vector<double> f;
        for (std::size_t i = 1; i < lines.size(); ++i) { f.push_back(lines[i].freq); }
        return f;
    }
}
