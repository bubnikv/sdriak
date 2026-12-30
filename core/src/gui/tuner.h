#pragma once
#include <string>
#include <module.h>

namespace tuner {
    enum {
        TUNER_MODE_CENTER,
        TUNER_MODE_NORMAL,
        TUNER_MODE_LOWER_HALF,
        TUNER_MODE_UPPER_HALF,
        TUNER_MODE_IQ_ONLY,
        _TUNER_MODE_COUNT
    };

    void tune(int mode, std::string vfoName, double freq);

    // Puts the display's centre at freq like the user dragging the frequency
    // scale: the main window tunes the source, moves the frequency selector and
    // saves the frequency in its next frame. The VFOs keep their offsets.
    // UI thread.
    void requestCenter(double freq);

    // Puts the display's centre, and the source with it, at freq, for a source
    // that decides on its own which band it delivers. The VFOs stay at their
    // absolute frequencies if keepVfoFrequencies, otherwise at their offsets
    // from the centre; one that would leave the span stops at its edge. A jump
    // of more than the span always keeps the offsets, since all VFOs would end
    // up at one edge. UI thread.
    void moveCenter(double freq, bool keepVfoFrequencies);

    // For synchronization with hardware radio, where the VFO frequency is locked at a fixed offset from IF center frequency.
    // For example, the QMX radio demodulates at +12kHz from the IQ center frequency.
    // Returns true if changed.
    bool lockVFOtoCenter(double offsetHz);
    // Stop synchroning VFO to IQ center frequency.
    void unlockVFO();
    // Returns true if the VFO is currently locked to the IQ center frequency.
    bool vfoLockedToCenter();
}
