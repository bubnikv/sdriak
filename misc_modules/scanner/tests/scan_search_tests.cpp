#include "scan_search.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <random>
#include <vector>

using namespace std::chrono_literals;
using namespace scanner;

void check(bool condition, const char* reason) {
    if (!condition) {
        std::cerr << reason << '\n';
        std::exit(1);
    }
}

// Compare the bin-based walk against a channel-by-channel scan on small
// views, including two directions, forced direction, and exact bin edges.
double reference(const Settings& settings, const Spectrum& fft, double current, bool up, bool forceDirection) {
    double next = current;
    const auto find = [&](bool forward) -> std::optional<double> {
        const double step = forward ? settings.interval : -settings.interval;
        const double halfPassband = fft.vfoWidth * (settings.passbandRatio / 200.0);
        const auto bin = [&](double frequency) {
            const double pixel = (frequency - fft.start) / fft.width * fft.size;
            return static_cast<int>(std::clamp(pixel, 0.0, double(fft.size - 1)));
        };
        for (double freq = current + step;; freq += step) {
            if (forward == up) { next = freq; }
            if (freq < settings.start || freq > settings.stop || freq - fft.vfoWidth / 2 < fft.start ||
                freq + fft.vfoWidth / 2 > fft.start + fft.width) { return {}; }
            for (int i = bin(freq - halfPassband); i <= bin(freq + halfPassband); ++i) {
                if (fft.bins[i] >= settings.level) { return freq; }
            }
        }
    };
    if (const auto first = find(up)) { return *first; }
    if (!forceDirection) {
        if (const auto opposite = find(!up)) { return *opposite; }
    }
    return up ? (next > settings.stop ? settings.start : next)
              : (next < settings.start ? settings.stop : next);
}

int main() {
    Settings settings;
    settings.interval = 0;
    check(!settings.valid(), "The scanner accepted a zero interval");
    settings.interval = 1;
    check(settings.valid(), "The scanner rejected a one-Hz interval");

    std::mt19937 random(8);
    const auto start = Clock::time_point(5s);
    for (int test = 0; test < 4000; ++test) {
        settings.start = 98000000;
        settings.stop = settings.start + 500;
        settings.interval = 1 + random() % 100;
        settings.passbandRatio = 1 + random() % 100;
        std::vector<float> bins(8 + random() % 32, -90.0f);
        for (float& bin : bins) {
            if (random() % 8 == 0) { bin = -30.0f; }
        }
        const double width = 1 + random() % 700;
        const double vfoWidth = 1 + random() % 150;
        const double offset = random() % 125;
        const Spectrum fft{bins.data(), static_cast<int>(bins.size()), settings.start + offset, width, vfoWidth, start};
        const double current = settings.start + random() % 501;
        for (const bool up : {true, false}) {
            for (const bool forced : {true, false}) {
                check(search(settings, fft, {}, current, up, forced).tune == reference(settings, fft, current, up, forced),
                      "Bin-based scan differed from the channel-by-channel search");
            }
        }
    }

    settings.interval = 1;
    settings.start = 1000000;
    settings.stop = 1000000000;
    settings.passbandRatio = 100;
    std::vector<float> bins(1000, -90.0f);
    Spectrum fft{bins.data(), static_cast<int>(bins.size()), settings.start, 100000000, 10000, start};
    const double current = settings.start + 5000;
    check(search(settings, fft, {}, current, true, false).tune == 100995001,
          "An empty wide view did not advance to its next channel");
    bins[10] = -40.0f;
    const auto found = search(settings, fft, {}, current, true, false);
    check(found.reception.receiving && found.tune == 1995000, "The scanner skipped a visible signal");

    fft.capturedAt += 1ms;
    auto reception = search(settings, fft, found.reception, *found.tune, true, false).reception;
    check(reception.lastSignal == fft.capturedAt, "A live signal did not extend reception");
    bins[10] = -90.0f;
    fft.capturedAt += settings.linger - 1ms;
    reception = search(settings, fft, reception, *found.tune, true, false).reception;
    check(reception.receiving, "Reception did not linger");
    fft.capturedAt += 1ms;
    check(!search(settings, fft, reception, *found.tune, true, false).reception.receiving,
          "The scanner stayed on a signal after the linger interval");

    const View view{100000000, 2000000};
    check(!hopNeedsSettle(view, view, 100500000, 200000), "A hop inside the unchanged view waited for a retune");
    check(!hopNeedsSettle(view, view, 100100000, 200000), "A passband touching the view edge waited for a retune");
    check(hopNeedsSettle(view, view, 100099999, 200000), "A passband past the view edge skipped the tuning delay");
    check(hopNeedsSettle(view, {view.start + 1000000, view.width}, 101500000, 200000),
          "A retune that moved the view skipped the tuning delay");
    check(hopNeedsSettle(view, {view.start, view.width / 2}, 100500000, 200000),
          "A changed view width skipped the tuning delay");
}
