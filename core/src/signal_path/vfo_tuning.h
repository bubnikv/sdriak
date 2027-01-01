#pragma once

#include <utils/event.h>

#include <atomic>
#include <cstdint>

// Where a VFO receives, relative to TuningModel's centre frequency in Hz.
struct VfoState {
    int reference = 1;         // VfoTuning::REF_CENTER
    double offset = 0.0;       // of the reference: what the user tunes
    double centerOffset = 0.0; // of the passband: middle and edges
    double lowerOffset = 0.0;
    double upperOffset = 0.0;
    double bandwidth = 0.0;

    // What the user may set.
    double minBandwidth = 0.0;
    double maxBandwidth = 0.0;
    bool bandwidthLocked = false;
    double snapInterval = 5000.0;

    // The passband is outside the source's IQ window (VFOManager::setIQWindow)
    // and the VFO is muted.
    bool outOfWindow = false;
};

// One VFO of the TuningModel. Changing it does not reach the DSP by itself:
// VFOManager's functions do that at once, and VFOManager::updateFromWaterfall()
// once per frame for what the user dragged. UI thread only, except where noted.
class VfoTuning {
public:
    // The part of the passband that stays when the bandwidth changes.
    enum {
        REF_LOWER,
        REF_CENTER,
        REF_UPPER,
        _REF_COUNT
    };

    VfoTuning() = default;
    VfoTuning(const VfoTuning&) = delete;
    VfoTuning& operator=(const VfoTuning&) = delete;

    const VfoState& state() const { return m_state; }

    // Any thread, while the VFO exists. Each value on its own is current; two of
    // them may come from before and after a change.
    double offset() const { return m_offset.load(std::memory_order_relaxed); }
    double centerOffset() const { return m_centerOffset.load(std::memory_order_relaxed); }
    double bandwidth() const { return m_bandwidth.load(std::memory_order_relaxed); }
    int reference() const { return m_reference.load(std::memory_order_relaxed); }

    void setOffset(double offset);
    void setCenterOffset(double offset);
    void setBandwidth(double bandwidth);
    void setReference(int reference);
    void setBandwidthLimits(double minBandwidth, double maxBandwidth, bool locked);
    void setSnapInterval(double interval) { m_state.snapInterval = interval; }
    void setOutOfWindow(bool outOfWindow);

    // The middle of the passband moved, and nobody has handled it yet.
    bool offsetChanged() const { return m_offsetChanged; }
    void clearOffsetChanged() { m_offsetChanged = false; }
    bool bandwidthChanged() const { return m_bandwidthChanged; }
    void clearBandwidthChanged() { m_bandwidthChanged = false; }

    // The user dragged an edge of the passband on the display; the new bandwidth
    // is set already.
    Event<double> onUserChangedBandwidth;

    // Differs after every change that is visible on the display.
    uint64_t revision() const { return m_revision; }

private:
    // After every change of m_state that other threads or the display see.
    void changed();

    VfoState m_state;
    // Copies of m_state for other threads.
    std::atomic<double> m_offset{0.0};
    std::atomic<double> m_centerOffset{0.0};
    std::atomic<double> m_bandwidth{0.0};
    std::atomic<int> m_reference{REF_CENTER};
    bool m_offsetChanged = false;
    bool m_bandwidthChanged = false;
    uint64_t m_revision = 1;
};
