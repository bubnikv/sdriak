#include "QmxCatStatus.h"

#include <qmx/BirdieSuppressor.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
using S = std::complex<float>; using qmx::BirdieSuppressor;
static int failures = 0;
static void check(bool ok, const char* what, double v) { std::printf("%s %s (%.2f)\n", ok ? "ok  " : "FAIL", what, v); failures += !ok; }
static const double fs = BirdieSuppressor::kSampleRate, pi2 = 6.283185307179586;
static double level(const std::vector<S>& x, double f, double t0, double t1) { // dBFS, Hann
    std::size_t a = std::size_t(t0 * fs), n = std::size_t((t1 - t0) * fs); std::complex<double> s; for (std::size_t i = 0; i < n; ++i) { double w = 1 - std::cos(pi2 * i / n); s += w * std::complex<double>(x[a + i]) * std::polar(1.0, -pi2 * std::fmod(f * (a + i) / fs, 1.0)); } return 20 * std::log10(std::abs(s) / n + 1e-15); }
int main() {
    const qmx::PllSetting pll{ 64, 36, 14375, 25000 }; // 20m
    BirdieSuppressor s; s.retune(pll, 0.13); auto F = s.lineFrequencies();
    std::mt19937 rng(1); std::normal_distribution<float> g(0.f, 2e-5f); std::uniform_real_distribution<double> u(0, 1);
    std::vector<S> x(std::size_t(14 * fs)); for (auto& v : x) { v = S(g(rng), g(rng)) + S(3e-3f, 1e-3f); }
    auto tone = [&](double f, double amp, double from) { double p = u(rng); for (std::size_t i = std::size_t(from * fs); i < x.size(); ++i) { x[i] += S(std::polar(amp, pi2 * std::fmod(p + f * i / fs, 1.0))); } };
    check(F.size() >= 2, "formula finds lines", double(F.size()));
    for (std::size_t i = 0; i < F.size(); i += 2) { tone(F[i], 1e-3, 0); }
    double free = 0; for (double f = 3001; free == 0; f += 137) { bool ok = true; for (double l : F) { ok &= std::abs(l - f) > 60; } if (ok) { free = f; } }
    tone(free, 1e-2, 0); tone(F[0] + 1.0, 1e-3, 8.0); // station elsewhere; station 1 Hz from a birdie, from 8 s
    auto y = x; for (std::size_t i = 0, k = 0; i < y.size(); ++k) { std::size_t n = std::min<std::size_t>(y.size() - i, 1 + (k * 7919) % 2500); s.process(&y[i], n); i += n; }
    double worst = -300; for (std::size_t i = 0; i < F.size(); i += 2) { worst = std::max(worst, level(y, F[i], 5, 7.9) + 60); }
    check(worst < -45, "birdies suppressed, dB", worst);
    check(std::abs(level(y, free, 5, 7.9) - level(x, free, 5, 7.9)) < 0.05, "station elsewhere untouched, dB", level(y, free, 5, 7.9) - level(x, free, 5, 7.9));
    check(std::abs(level(y, F[0] + 1, 9, 13.9) + 60) < 0.5, "station 1 Hz away kept, dBFS", level(y, F[0] + 1, 9, 13.9));
    check(y[100] == x[100], "settling passes audio unchanged", 0);
    check(s.stats().active, "active", s.stats().removedDbfs);
    BirdieSuppressor q; q.retune(pll, 0); std::vector<S> z(std::size_t(5 * fs)); for (auto& v : z) { v = S(g(rng), g(rng)); } auto z0 = z; q.process(z.data(), z.size()); double d = 0, e = 0; for (std::size_t i = 0; i < z.size(); ++i) { d += std::norm(z[i] - z0[i]); e += std::norm(z0[i]); }
    check(d < 1e-3 * e, "noise only: change relative to noise, dB", 10 * std::log10(d / e + 1e-30));
    q.retune({}); z = z0; q.process(z.data(), z.size()); check(z == z0, "unknown LO: bypass", 0);
    qmx::detail::QmxCatStatusParser parser;
    auto feed = [&](const std::string& t) { parser.feedBytes(t.data(), t.size()); return parser.snapshot(); };
    check(!feed("?;PL14062099|64|35;PL1|0|35|1|2;PL14062099|64|35|x|7;PL1|64|35|1|0;").hasPll(), "malformed PL responses ignored", 0);
    const auto st = feed("PL14062099|64|36|1|7;IF;");
    check(st.hasPll() && st.pll == qmx::PllSetting{ 64, 36, 1, 7 }, "PL response parsed", st.pll.loHz());
    std::printf("%d failures\n", failures); return failures != 0;
}
