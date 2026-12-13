#include <cstdio>

#include "ofdm_fine_frequency.h"

int main() {
    dab::FineFrequencyOffset offset;
    constexpr float wrap = 0.25f;
    constexpr float delta = 0.125f;
    const auto oldFrame = offset.generation();

    offset.adjust(delta, wrap, oldFrame);
    if (offset.get() != delta) {
        std::fputs("The active frame's correction was lost\n", stderr);
        return 1;
    }

    offset.reset();
    if (offset.get() != 0.0f || offset.generation() == oldFrame) {
        std::fputs("Reset did not clear the offset and advance the generation\n", stderr);
        return 1;
    }

    // Deliver the old frame's correction after the reset.
    offset.adjust(delta, wrap, oldFrame);
    if (offset.get() != 0.0f) {
        std::fputs("A late correction undid the reset\n", stderr);
        return 1;
    }

    offset.adjust(-delta, wrap);
    offset.adjust(-delta / 2, wrap, offset.generation());
    if (offset.get() != -3 * delta / 2) {
        std::fputs("Corrections did not resume after the reset\n", stderr);
        return 1;
    }
}
