#pragma once

#include <atomic>

// What the receiver is tuned to. The waterfall shows it and changes it with
// the user's input; everything else reads and changes it here, without a GUI.
class TuningModel {
public:
    // Centre of the displayed spectrum in Hz: the hardware frequency less
    // SourceManager's tuning offset. Written on the UI thread only, readable
    // from any thread. Setting it does not tune the source; see
    // SourceManager::tune().
    double centerFrequency() const { return m_centerFrequency.load(); }
    void setCenterFrequency(double frequency) { m_centerFrequency.store(frequency); }

private:
    std::atomic<double> m_centerFrequency{0.0};
};
