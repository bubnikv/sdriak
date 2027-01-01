#pragma once

#include <signal_path/vfo_tuning.h>
#include <utils/event.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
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

    // Width of the displayed spectrum in Hz around centerFrequency(), whatever
    // the view is zoomed to: core::setInputSampleRate() and
    // core::setDisplaySpan() set it through the waterfall, which adapts view and
    // VFOs. Written on the UI thread only, readable from any thread.
    double span() const { return m_span.load(); }
    void setSpan(double span) { m_span.store(span); }

    // The source decides on the centre: dragging the frequency scale past the
    // edge of the span does not move it. The wheel and the arrow keys still do.
    // UI thread only.
    bool centerLocked() const { return m_centerLocked; }
    void setCenterLocked(bool locked) { m_centerLocked = locked; }

    // The VFOs by name; VFOManager adds and removes them. UI thread only.
    using Vfos = std::map<std::string, std::unique_ptr<VfoTuning>>;
    const Vfos& vfos() const { return m_vfos; }
    // nullptr if there is none of that name.
    VfoTuning* findVfo(const std::string& name) const {
        const auto it = m_vfos.find(name);
        return it == m_vfos.end() ? nullptr : it->second.get();
    }
    VfoTuning& addVfo(const std::string& name) {
        auto& vfo = *(m_vfos[name] = std::make_unique<VfoTuning>());
        onVfoAdded.emit(name);
        return vfo;
    }
    // If it is the selected one, the first of the others is selected.
    void removeVfo(const std::string& name) {
        onVfoRemove.emit(name);
        m_vfos.erase(name);
        if (m_selectedVfo == name) { selectFirstVfo(); }
    }

    // For a display of the VFOs: after one was added, before one is removed.
    // Modules use VFOManager's events, where the VFO is complete.
    Event<std::string> onVfoAdded;
    Event<std::string> onVfoRemove;

    // The displayed frequencies the source can tune to, in Hz;
    // SourceManager::setTuningLimits() sets them. UI thread only.
    struct Limits {
        bool active = false;
        uint64_t min = 0;
        uint64_t max = 0;
    };
    const Limits& limits() const { return m_limits; }
    void setLimits(uint64_t min, uint64_t max) { m_limits = { true, min, max }; }
    void clearLimits() { m_limits.active = false; }

    // Name of the VFO that the user's tuning applies to, empty if there is
    // none. UI thread only; other threads take a copy.
    const std::string& selectedVfo() const { return m_selectedVfo; }
    std::string copySelectedVfo() const {
        std::lock_guard lock(m_selectionMtx);
        return m_selectedVfo;
    }
    void selectVfo(const std::string& name) {
        if (name == m_selectedVfo) { return; }
        {
            std::lock_guard lock(m_selectionMtx);
            m_selectedVfo = name;
        }
        m_selectionChanged = true;
    }
    void selectFirstVfo() { selectVfo(m_vfos.empty() ? "" : m_vfos.begin()->first); }
    // True once after the selection changed. For the main window, which then
    // shows the VFO's frequency.
    bool takeSelectionChanged() { return std::exchange(m_selectionChanged, false); }

private:
    std::atomic<double> m_centerFrequency{0.0};
    std::atomic<double> m_span{1.0}; // never zero: displays divide by it
    bool m_centerLocked = false;
    Limits m_limits;
    Vfos m_vfos;
    std::string m_selectedVfo;
    mutable std::mutex m_selectionMtx; // for writing it, and for reading it on other threads
    bool m_selectionChanged = false;
};
