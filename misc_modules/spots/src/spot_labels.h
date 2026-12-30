#pragma once

#include "spot_session.h"

#include <gui/spectrum_labels.h>

struct SpotLabels {
    std::vector<gui::SpectrumLabel> labels; // the ids are indices of the view
    // When the first of them is too old to be shown.
    std::optional<std::chrono::system_clock::time_point> expiry;
};

// colorOf returns no color for a spot whose source is not shown.
SpotLabels makeSpotLabels(const SpotSession::View& spots, std::chrono::minutes lifetime, std::chrono::system_clock::time_point now,
                          const std::function<std::optional<uint32_t>(const SpotSession::Entry&)>& colorOf);

gui::SpectrumLabelTooltip spotTooltip(const Spot& spot, std::chrono::system_clock::time_point now);
