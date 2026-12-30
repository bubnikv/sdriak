#include "spot_labels.h"

#include <utils/freq_formatting.h>

static std::string formatDuration(std::chrono::system_clock::duration duration) {
    char buf[128];
    long long sec = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    if (sec < 0) { sec = 0; }
    if (sec < 60) {
        snprintf(buf, sizeof(buf), "%llds", sec);
    } else if (sec < 3600) {
        snprintf(buf, sizeof(buf), "%lldm %02llds", sec / 60, sec % 60);
    } else if (sec < 24 * 3600) {
        snprintf(buf, sizeof(buf), "%lldh %02lldm", sec / 3600, (sec % 3600) / 60);
    } else {
        snprintf(buf, sizeof(buf), "%lldd", sec / (24 * 3600));
    }
    return buf;
}

SpotLabels makeSpotLabels(const SpotSession::View& spots, std::chrono::minutes lifetime, std::chrono::system_clock::time_point now,
                          const std::function<std::optional<uint32_t>(const SpotSession::Entry&)>& colorOf) {
    SpotLabels result;
    for (size_t i = 0; i < spots.size(); ++i) {
        const auto& spot = spots[i].spot;
        const auto expiry = spot.spotTime + lifetime;
        if (expiry < now) { continue; }
        const auto color = colorOf(spots[i]);
        if (!color) { continue; }
        result.labels.push_back({ i, spot.frequency, spot.label, *color });
        if (!result.expiry || expiry < *result.expiry) { result.expiry = expiry; }
    }
    return result;
}

gui::SpectrumLabelTooltip spotTooltip(const Spot& spot, std::chrono::system_clock::time_point now) {
    return { spot.label, {
        "Frequency: " + utils::formatFreq(spot.frequency),
        "Location: " + spot.location,
        "Spotter: " + spot.spotter,
        "Last spotted: " + formatDuration(now - spot.spotTime) + " ago",
        "Comment: " + spot.comment,
    } };
}
