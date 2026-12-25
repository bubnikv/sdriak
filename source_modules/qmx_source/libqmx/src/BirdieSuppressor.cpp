#include <qmx/BirdieSuppressor.h>

#include <algorithm>
#include <cmath>

namespace qmx {
    namespace {
        constexpr double kPi = 3.14159265358979323846;
        constexpr double kRef = 25e6;                               // TCXO
        constexpr double kMclk = kRef * 117.0 / 119.0;              // I2S master clock, 24.579832 MHz
        constexpr double kSupply = 168e6 / 1444.0;                  // 5V / 3.3V converter PWM
        constexpr int kRefHarmonics = 160;                          // LO harmonics mixing with 25 MHz harmonics
        constexpr int kMclkHarmonics = 40;
        constexpr int kSupplyHarmonics = 5;                         // odd only
        constexpr double kMinFreq = 250.0;                          // closer to the LO the lines are too dense and the DC noise hides them
        constexpr double kMaxFreq = 23000.0;
        constexpr double kMinSpacing = 1.5;
        constexpr double kSignificance = 4.0;                       // sigma
        constexpr double kRidge = 3e-3;
        constexpr int kLanes = 8;

        // Eight interleaved phasors, each advancing by eight samples: vectorizes without intrinsics on any target.
        struct Oscillator {
            float re[kLanes], im[kLanes], stepRe, stepIm;

            Oscillator(double cycles, double cyclesPerSample) {
                for (int i = 0; i < kLanes; ++i) {
                    const double x = 2.0 * kPi * (cycles + i * cyclesPerSample);
                    re[i] = float(std::cos(x));
                    im[i] = float(std::sin(x));
                }
                const double s = 2.0 * kPi * cyclesPerSample * kLanes;
                stepRe = float(std::cos(s));
                stepIm = float(std::sin(s));
            }

            void advance() {
                for (int i = 0; i < kLanes; ++i) {
                    const float r = re[i] * stepRe - im[i] * stepIm;
                    im[i] = re[i] * stepIm + im[i] * stepRe;
                    re[i] = r;
                }
            }
        };

        // out[n] += amp * e^{j2pi(phase + n f)}
        void addTone(float* out, std::size_t count, double phase, double f, std::complex<double> amp) {
            Oscillator o(phase, f);
            const float ar = float(amp.real()), ai = float(amp.imag());
            std::size_t n = 0;
            for (; n + kLanes <= count; n += kLanes, out += 2 * kLanes) {
                for (int i = 0; i < kLanes; ++i) {
                    out[2 * i] += o.re[i] * ar - o.im[i] * ai;
                    out[2 * i + 1] += o.re[i] * ai + o.im[i] * ar;
                }
                o.advance();
            }
            for (int i = 0; n < count; ++n, ++i) {
                out[2 * i] += o.re[i] * ar - o.im[i] * ai;
                out[2 * i + 1] += o.re[i] * ai + o.im[i] * ar;
            }
        }

        // sum of in[n] * e^{-j2pi(phase + n f)}
        std::complex<double> correlate(const float* in, std::size_t count, double phase, double f) {
            Oscillator o(phase, f);
            float sr[kLanes] = {}, si[kLanes] = {};
            std::size_t n = 0;
            for (; n + kLanes <= count; n += kLanes, in += 2 * kLanes) {
                for (int i = 0; i < kLanes; ++i) {
                    sr[i] += in[2 * i] * o.re[i] + in[2 * i + 1] * o.im[i];
                    si[i] += in[2 * i + 1] * o.re[i] - in[2 * i] * o.im[i];
                }
                o.advance();
            }
            for (int i = 0; n < count; ++n, ++i) {
                sr[i] += in[2 * i] * o.re[i] + in[2 * i + 1] * o.im[i];
                si[i] += in[2 * i + 1] * o.re[i] - in[2 * i] * o.im[i];
            }
            double r = 0.0, q = 0.0;
            for (int i = 0; i < kLanes; ++i) { r += sr[i]; q += si[i]; }
            return { r, q };
        }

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
        model.resize(kBlock);
        rest.resize(kBlock);
        residual.resize(kBlock);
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
            if (std::abs(f) < kMinFreq || std::abs(f) > kMaxFreq || lines.size() > kMaxLines) { continue; }
            const bool near = std::any_of(lines.begin(), lines.end(), [f](const Line& l) { return std::abs(l.freq - f) < kMinSpacing; });
            if (near) { continue; }
            Line l;
            l.freq = f;
            lines.push_back(l);
        }
    }

    void BirdieSuppressor::buildLines(double lo) {
        lines.push_back({});    // DC
        for (int p = 1; p <= kRefHarmonics; ++p) { addLine(distanceToMultiple(p * lo, kRef)); }
        for (int p = 1; p <= kMclkHarmonics; ++p) { addLine(distanceToMultiple(p * lo, kMclk)); }
        for (int p = 1; p <= kSupplyHarmonics; p += 2) { addLine(distanceToMultiple(p * lo, kSupply)); }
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
            residual[i] = in[i] * float(w);
            acquirePower += w * std::norm(in[i]);
        }
        const float* x = reinterpret_cast<const float*>(residual.data());
        for (Line& l : lines) {
            const double f = l.freq / kSampleRate;
            l.sum += correlate(x, count, l.phase, f);
            l.phase = std::fmod(l.phase + f * double(count), 1.0);
        }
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
        std::fill_n(model.begin(), count, Sample());
        std::fill_n(rest.begin(), count, Sample());
        for (const Line& l : lines) {
            addTone(reinterpret_cast<float*>((l.significant ? model : rest).data()), count, l.phase, l.freq / kSampleRate, l.amp);
        }
        for (std::size_t i = 0; i < count; ++i) {
            io[i] -= model[i];
            residual[i] = io[i] - rest[i];
        }
        for (Line& l : lines) {
            const double f = l.freq / kSampleRate;
            l.sum += correlate(reinterpret_cast<const float*>(residual.data()), count, l.phase, f);
            l.phase = std::fmod(l.phase + f * double(count), 1.0);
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
