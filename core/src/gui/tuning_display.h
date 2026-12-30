#pragma once

namespace gui {
    // Connects the main waterfall and the frequency selector to the signal
    // path: from here on they show the VFOs of sigpath::tuningModel and the
    // centre a source reports, and the user's pending input holds such a
    // report back. The waterfall also takes the FFT size of
    // sigpath::iqFrontEnd. Not in --server mode. Further calls do nothing. UI thread.
    void connectTuningDisplay();
}
