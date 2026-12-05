#pragma once

#include <chrono>
#include <optional>

namespace scanner {
    using Clock = std::chrono::steady_clock;

    struct Settings {
        double start = 88000000.0;
        double stop = 108000000.0;
        double interval = 100000.0;
        double passbandRatio = 10.0;
        float level = -50.0f;
        std::chrono::milliseconds linger{1000};

        bool valid() const;
    };

    struct Spectrum {
        const float* bins;
        int size;
        double start;
        double width;
        double vfoWidth;
        Clock::time_point capturedAt;
    };

    struct Reception {
        bool receiving = false;
        Clock::time_point lastSignal{};
    };

    struct Decision {
        Reception reception;
        std::optional<double> tune;
    };

    Decision search(const Settings& settings, const Spectrum& fft, Reception reception, double current,
                    bool up, bool forceDirection);

    // The visible span around a hop, in display frequency.
    struct View {
        double start;
        double width;
    };

    // A hop needs the tuning delay when the source retuned, seen as a moved
    // view, or when the VFO passband at frequency does not fit in the view.
    // Otherwise the current spectrum already covers the new channel.
    bool hopNeedsSettle(View before, View after, double frequency, double vfoWidth);
}
