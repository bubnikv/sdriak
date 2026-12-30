#pragma once

#include <utility>
#include <vector>

namespace sigpath {
    // The passbands [lo, hi] of the VFOs that receive from the source's main IQ
    // stream, the selected VFO first: IQWindowInput::passbands. Offsets from
    // the display centre in Hz. A VFO fed by a stream of its own
    // (VFOManager::routeVFOInput) is left out. UI thread.
    std::vector<std::pair<double, double>> vfoPassbands();
}
