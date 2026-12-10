#pragma once

#include <config.h>

#include <array>

namespace mirisdr_source {
    inline bool hasEricekSettings(const json& saved) {
        return saved.contains("gain_lna") || saved.contains("gain_mixer") || saved.contains("gain_mb")
            || saved.contains("gain_bb") || saved.contains("biasTee");
    }

    inline int savedBandwidthHz(const json& saved) {
        if (saved.contains("bandwidthHz")) {
            int hz = 0;
            config_detail::getValue(&saved, "bandwidthHz", hz);
            return hz;
        }

        int index = -1;
        if (!config_detail::getValue(&saved, "bandwidth", index) || index < 0) { return 0; }
        const auto position = static_cast<std::size_t>(index);
        const bool ericek = hasEricekSettings(saved);
        const bool cropinghigh = saved.contains("devset_autogain") || saved.contains("devset_iffreq")
            || saved.contains("devset_hwf");
        if (ericek && !cropinghigh) {
            constexpr std::array<int, 9> bandwidths{{14000000, 8000000, 7000000, 6000000,
                5000000, 1536000, 600000, 300000, 200000}};
            return position < bandwidths.size() ? bandwidths[position] : 0;
        }
        if (cropinghigh && !ericek) {
            constexpr std::array<int, 8> bandwidths{{200000, 300000, 600000, 1536000,
                5000000, 6000000, 7000000, 8000000}};
            return position < bandwidths.size() ? bandwidths[position] : 0;
        }

        // A bare index and the shared SDRPPClean/SDRMinusMinus keys do not
        // identify how the old module was using bandwidth. Keep Auto.
        return 0;
    }
}
