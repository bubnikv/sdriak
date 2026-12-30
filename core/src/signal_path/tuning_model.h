#pragma once

#include <atomic>
#include <string>
#include <utility>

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

    // Name of the VFO that the user's tuning applies to, empty if there is
    // none. UI thread only.
    const std::string& selectedVfo() const { return m_selectedVfo; }
    void selectVfo(const std::string& name) {
        if (name == m_selectedVfo) { return; }
        m_selectedVfo = name;
        m_selectionChanged = true;
    }
    // True once after the selection changed. For the main window, which then
    // shows the VFO's frequency.
    bool takeSelectionChanged() { return std::exchange(m_selectionChanged, false); }

private:
    std::atomic<double> m_centerFrequency{0.0};
    std::string m_selectedVfo;
    bool m_selectionChanged = false;
};
