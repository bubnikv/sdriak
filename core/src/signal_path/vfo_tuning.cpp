#include <signal_path/vfo_tuning.h>

void VfoTuning::changed() {
    m_offset.store(m_state.offset, std::memory_order_relaxed);
    m_centerOffset.store(m_state.centerOffset, std::memory_order_relaxed);
    m_bandwidth.store(m_state.bandwidth, std::memory_order_relaxed);
    m_reference.store(m_state.reference, std::memory_order_relaxed);
    ++m_revision;
}

void VfoTuning::setOffset(double offset) {
    const double bandwidth = m_state.bandwidth;
    m_state.offset = offset;
    if (m_state.reference == REF_CENTER) {
        m_state.centerOffset = offset;
        m_state.lowerOffset = offset - (bandwidth / 2.0);
        m_state.upperOffset = offset + (bandwidth / 2.0);
    }
    else if (m_state.reference == REF_LOWER) {
        m_state.lowerOffset = offset;
        m_state.centerOffset = offset + (bandwidth / 2.0);
        m_state.upperOffset = offset + bandwidth;
    }
    else if (m_state.reference == REF_UPPER) {
        m_state.upperOffset = offset;
        m_state.centerOffset = offset - (bandwidth / 2.0);
        m_state.lowerOffset = offset - bandwidth;
    }
    m_offsetChanged = true;
    changed();
}

void VfoTuning::setCenterOffset(double offset) {
    const double half = m_state.bandwidth / 2.0;
    m_state.centerOffset = offset;
    m_state.lowerOffset = offset - half;
    m_state.upperOffset = offset + half;
    m_state.offset = m_state.reference == REF_LOWER ? m_state.lowerOffset
                   : m_state.reference == REF_UPPER ? m_state.upperOffset : offset;
    m_offsetChanged = true;
    changed();
}

void VfoTuning::setBandwidth(double bandwidth) {
    if (m_state.bandwidth == bandwidth || bandwidth < 0) { return; }
    m_state.bandwidth = bandwidth;
    if (m_state.reference == REF_CENTER) {
        m_state.lowerOffset = m_state.centerOffset - (bandwidth / 2.0);
        m_state.upperOffset = m_state.centerOffset + (bandwidth / 2.0);
    }
    else if (m_state.reference == REF_LOWER) {
        m_state.centerOffset = m_state.lowerOffset + (bandwidth / 2.0);
        m_state.upperOffset = m_state.lowerOffset + bandwidth;
        m_offsetChanged = true;
    }
    else if (m_state.reference == REF_UPPER) {
        m_state.centerOffset = m_state.upperOffset - (bandwidth / 2.0);
        m_state.lowerOffset = m_state.upperOffset - bandwidth;
        m_offsetChanged = true;
    }
    m_bandwidthChanged = true;
    changed();
}

void VfoTuning::setReference(int reference) {
    if (m_state.reference == reference || reference < 0 || reference >= _REF_COUNT) { return; }
    m_state.reference = reference;
    setOffset(m_state.offset);
}

void VfoTuning::setBandwidthLimits(double minBandwidth, double maxBandwidth, bool locked) {
    m_state.minBandwidth = minBandwidth;
    m_state.maxBandwidth = maxBandwidth;
    m_state.bandwidthLocked = locked;
}

void VfoTuning::setOutOfWindow(bool outOfWindow) {
    if (m_state.outOfWindow == outOfWindow) { return; }
    m_state.outOfWindow = outOfWindow;
    changed();
}
