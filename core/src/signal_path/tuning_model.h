#pragma once

#include <signal_path/vfo_tuning.h>

#include <atomic>
#include <map>
#include <memory>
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

    // The VFOs by name; VFOManager adds and removes them. UI thread only.
    using Vfos = std::map<std::string, std::unique_ptr<VfoTuning>>;
    const Vfos& vfos() const { return m_vfos; }
    // nullptr if there is none of that name.
    VfoTuning* findVfo(const std::string& name) const {
        const auto it = m_vfos.find(name);
        return it == m_vfos.end() ? nullptr : it->second.get();
    }
    VfoTuning& addVfo(const std::string& name) { return *(m_vfos[name] = std::make_unique<VfoTuning>()); }
    // If it is the selected one, the first of the others is selected.
    void removeVfo(const std::string& name) {
        m_vfos.erase(name);
        if (m_selectedVfo == name) { selectFirstVfo(); }
    }

    // Name of the VFO that the user's tuning applies to, empty if there is
    // none. UI thread only.
    const std::string& selectedVfo() const { return m_selectedVfo; }
    void selectVfo(const std::string& name) {
        if (name == m_selectedVfo) { return; }
        m_selectedVfo = name;
        m_selectionChanged = true;
    }
    void selectFirstVfo() { selectVfo(m_vfos.empty() ? "" : m_vfos.begin()->first); }
    // True once after the selection changed. For the main window, which then
    // shows the VFO's frequency.
    bool takeSelectionChanged() { return std::exchange(m_selectionChanged, false); }

private:
    std::atomic<double> m_centerFrequency{0.0};
    Vfos m_vfos;
    std::string m_selectedVfo;
    bool m_selectionChanged = false;
};
