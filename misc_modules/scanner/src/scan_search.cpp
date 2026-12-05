#include "scan_search.h"

#include <algorithm>
#include <cmath>

namespace scanner {
    bool Settings::valid() const {
        return std::isfinite(start) && std::isfinite(stop) && start <= stop &&
               std::isfinite(interval) && interval > 0 && start + interval > start && stop - interval < stop &&
               std::isfinite(passbandRatio) && passbandRatio > 0 && passbandRatio <= 100 &&
               std::isfinite(level);
    }

    namespace {
        int binAt(const Spectrum& fft, double frequency) {
            const double bin = (frequency - fft.start) / fft.width * fft.size;
            return static_cast<int>(std::clamp(bin, 0.0, double(fft.size - 1)));
        }

        bool hasSignal(const Spectrum& fft, double frequency, double halfWidth, float level) {
            const int first = binAt(fft, frequency - halfWidth);
            const int last = binAt(fft, frequency + halfWidth);
            for (int bin = first; bin <= last; ++bin) {
                if (fft.bins[bin] >= level) { return true; }
            }
            return false;
        }

        struct VisibleSearch {
            std::optional<double> signal;
            double next;
        };

        VisibleSearch searchVisible(const Settings& settings, const Spectrum& fft, double current, bool up) {
            const int direction = up ? 1 : -1;
            const double step = direction * settings.interval;
            const auto frequency = [&](double steps) { return current + step * steps; };
            const double first = frequency(1);
            const double low = std::max(settings.start, fft.start + fft.vfoWidth / 2);
            const double high = std::min(settings.stop, fft.start + fft.width - fft.vfoWidth / 2);
            if (first < low || first > high) { return {{}, first}; }

            // Look for the first channel whose passband contains a hot bin.
            // Iterate bins so a small channel interval cannot turn a wide view
            // into millions of overlapping passband checks.
            const double halfWidth = fft.vfoWidth * (settings.passbandRatio / 200.0);
            const int firstBin = binAt(fft, first + (up ? -halfWidth : halfWidth));
            const int lastBin = binAt(fft, up ? high + halfWidth : low - halfWidth);
            const double binWidth = fft.width / fft.size;
            for (int bin = firstBin; up ? bin <= lastBin : bin >= lastBin; bin += direction) {
                if (!(fft.bins[bin] >= settings.level)) { continue; }
                const double edge = fft.start + (up ? bin : bin + 1) * binWidth;
                const double distance = (up ? edge - halfWidth - current : current - edge - halfWidth);
                // The upper bin edge belongs to the following bin. Confirm
                // the computed candidate with the same rounding as hasSignal.
                double steps = std::max(1.0, up ? std::ceil(distance / settings.interval)
                                                : std::floor(distance / settings.interval) + 1);
                double candidate = frequency(steps);
                if (up ? binAt(fft, candidate + halfWidth) < bin : binAt(fft, candidate - halfWidth) > bin) {
                    candidate = frequency(steps + 1);
                }
                if (candidate >= low && candidate <= high &&
                    binAt(fft, candidate - halfWidth) <= bin && binAt(fft, candidate + halfWidth) >= bin) {
                    return {candidate, candidate};
                }
            }

            // Advance one channel beyond those already checked in this view.
            const double limit = up ? high : low;
            const double steps = std::floor((limit - current) / step);
            const double next = frequency(steps + 1);
            return {{}, (up ? next > limit : next < limit) ? next : frequency(steps + 2)};
        }
    }

    Decision search(const Settings& settings, const Spectrum& fft, Reception reception, double current,
                    bool up, bool forceDirection) {
        if (reception.receiving) {
            if (hasSignal(fft, current, fft.vfoWidth / 2, settings.level)) {
                reception.lastSignal = fft.capturedAt;
            }
            else if (fft.capturedAt - reception.lastSignal >= settings.linger) {
                reception.receiving = false;
            }
            return {reception, {}};
        }

        const auto forward = searchVisible(settings, fft, current, up);
        auto found = forward.signal;
        if (!found && !forceDirection) { found = searchVisible(settings, fft, current, !up).signal; }
        if (found) { return {{true, fft.capturedAt}, found}; }

        const double next = forward.next;
        return {reception, up ? (next > settings.stop ? settings.start : next)
                              : (next < settings.start ? settings.stop : next)};
    }

    bool hopNeedsSettle(View before, View after, double frequency, double vfoWidth) {
        if (before.start != after.start || before.width != after.width) { return true; }
        return frequency - vfoWidth / 2 < after.start || frequency + vfoWidth / 2 > after.start + after.width;
    }
}
