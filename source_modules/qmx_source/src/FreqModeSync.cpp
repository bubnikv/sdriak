#include "FreqModeSync.h"

#include <core.h>
#include <gui/gui.h>
#include <gui/tuner.h>
#include <module_com.h>
#include <radio_interface.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>

#include <cmath>
#include <string>
#include <utility>


// Frequency model

double FreqModeSync::qmxRigToIqOffset(const qmx::QmxStatus& status) {
    const double cwOffsetHz = status.hasCwOffset() ? static_cast<double>(status.cwOffsetHz) : kQmxDefaultCwOffsetHz;
    double offset = kQmxIfOffsetHz;
    if (!status.hasMode())
        return offset;
    switch (status.mode) {
    case qmx::QmxMode::CW:  return offset + cwOffsetHz;
    case qmx::QmxMode::CWR: return offset - cwOffsetHz;
    default:                return offset;
    }
}

double FreqModeSync::rigFrequencyToCenterFrequency(std::int64_t rigFreq, const qmx::QmxStatus& status) {
    return static_cast<double>(rigFreq) - qmxRigToIqOffset(status);
}

std::int64_t FreqModeSync::centerFrequencyToRigFrequency(double centerFreq, const qmx::QmxStatus& status) {
    return static_cast<std::int64_t>(std::llround(centerFreq + qmxRigToIqOffset(status)));
}

std::int64_t FreqModeSync::effectiveReceiveRigFrequency(const qmx::QmxStatus& status) {
    std::int64_t frequency = status.frequency;
    if (status.hasRit() && status.hasRitEnabled() && status.ritEnabled)
        frequency += status.ritHz;
    return frequency;
}

int FreqModeSync::qmxModeToRadioIface(qmx::QmxMode mode) {
    switch (mode) {
    case qmx::QmxMode::LSB: return RADIO_IFACE_MODE_LSB;
    case qmx::QmxMode::USB: return RADIO_IFACE_MODE_USB;
    case qmx::QmxMode::CW:  return RADIO_IFACE_MODE_CW;
    case qmx::QmxMode::CWR: return RADIO_IFACE_MODE_CWR;
    default:                return -1;
    }
}

qmx::QmxMode FreqModeSync::radioIfaceToQmxMode(int radioMode) {
    switch (radioMode) {
    case RADIO_IFACE_MODE_LSB: return qmx::QmxMode::LSB;
    case RADIO_IFACE_MODE_USB: return qmx::QmxMode::USB;
    case RADIO_IFACE_MODE_CW:  return qmx::QmxMode::CW;
    case RADIO_IFACE_MODE_CWR: return qmx::QmxMode::CWR;
    default:                   return qmx::QmxMode::UNKNOWN;
    }
}

void FreqModeSync::setDevice(qmx::QmxDevice* device) {
    m_device = device;
}

void FreqModeSync::start(double initialFreq, bool syncVfo) {
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_pendingStatus = {};
        m_hasPendingStatus = false;
    }
    m_status = {};
    m_hasStatus = false;
    m_iqCenterFreq = initialFreq;
    m_syncVfo = syncVfo;
    m_lastModeSentToQmx = -1;
    m_running = true;
}

void FreqModeSync::stop() {
    m_running = false;
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_pendingStatus = {};
        m_hasPendingStatus = false;
    }
    m_status = {};
    m_hasStatus = false;
    m_lastModeSentToQmx = -1;
}

// Called by SDR++ when the IQ center frequency changes (tune callback, GUI thread).
// This is the SDR++ -> QMX direction. We:
//   1. Compute the new rig frequency from the cached status.
//   2. Send that rig frequency to QMX.
//   3. Update the cached status so it reflects the new rig frequency immediately
//      (as if QMX had already confirmed it).
//   4. If syncVfo: place the SDR++ VFO at the new rig frequency.
// This way the cached status is always the source of truth and tick() won't
// produce a feedback bounce.
void FreqModeSync::onIqCenterChanged(double newFreq) 
{
    if (m_insideIqCenterFreqCallback)
        return;

    class Guard {
    public:
        Guard(bool& flag) : m_flag(flag) { flag = true; }
        ~Guard() { m_flag = false; }
    private:
        bool& m_flag;
    };
    Guard guard(m_insideIqCenterFreqCallback);

    if (m_iqCenterFreq == newFreq)
        return;

    m_iqCenterFreq = newFreq;
//    flog::debug("FreqModeSync::onIqCenterChanged: {}", newFreq);

    if (!m_running || !m_hasStatus || !m_status.hasFrequency())
        return;
    if (m_status.hasTransmit() && m_status.transmit)
        return;

    // 1. Compute desired rig frequency.
    std::int64_t newRigFreq = centerFrequencyToRigFrequency(newFreq, m_status);
    std::int64_t curRigFreq = effectiveReceiveRigFrequency(m_status);
    if (newRigFreq == curRigFreq)
        return;

    // 2. Send to QMX (enqueued, non-blocking).
    //    Use the active receive VFO (A/B) from cached status to send FA or FB.
    int rxVfo = m_status.hasRxVfo() ? m_status.rxVfo : 0;
    std::string error;
    if (!m_device->setFrequency(newRigFreq, rxVfo, &error)) {
        flog::warn("FreqModeSync: {}", error);
        return;
    }
//    flog::debug("FreqModeSync::onIqCenterChanged: QMX frequency updated to {}", newRigFreq);

    // 3. Update cached status immediately.
    m_status.frequency = newRigFreq;
    m_status.setFlag(qmx::QmxStatusFlag::Frequency);
    assert(m_status.hasFrequency());
    // Also suppress a stale pending status from overwriting this.
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_pendingStatus.clearFlag(qmx::QmxStatusFlag::Frequency);
    }
#ifndef NDEBUG
    {
        const std::int64_t rigFreq = effectiveReceiveRigFrequency(m_status);
        const double centerFrequency = rigFrequencyToCenterFrequency(rigFreq, m_status);
        assert(std::llround(m_iqCenterFreq) == std::llround(centerFrequency));
    }
#endif // NDEBUG

    // 4. If syncVfo, move the SDR++ VFO to the rig frequency.
    if (m_syncVfo && gui::mainWindow.getTuningMode() == tuner::TUNER_MODE_NORMAL) {
        std::string vfoName = gui::waterfall.selectedVFO;
        if (!vfoName.empty() && sigpath::vfoManager.vfoExists(vfoName)) {
            double centerFreq = gui::waterfall.getCenterFrequency();
            double vfoAbsFreq = centerFreq + sigpath::vfoManager.getOffset(vfoName);
            if (std::llround(vfoAbsFreq) != newRigFreq)
                tuner::tune(tuner::TUNER_MODE_NORMAL, vfoName, static_cast<double>(newRigFreq));
            gui::waterfall.setViewOffset(newRigFreq - centerFreq);
        }
    }
}

void FreqModeSync::onStatusReceived(const qmx::QmxStatus& status) {
    std::lock_guard<std::mutex> lock(m_statusMutex);
//    if (status.hasFrequency() && (!m_pendingStatus.hasFlag(qmx::QmxStatusFlag::Frequency) || m_pendingStatus.frequency != status.frequency))
//        flog::debug("FreqModeSync::onStatusReceived: old QMX frequency {}, new QMX frequency {}", 
//            m_pendingStatus.hasFlag(qmx::QmxStatusFlag::Frequency) ? m_pendingStatus.frequency : -1, status.frequency);
    m_pendingStatus = status;
    m_hasPendingStatus = true;
//    flog::debug("FreqModeSync::onStatusReceived: QMX frequency updated to {}", status.hasFrequency() ? status.frequency : -1);
}

// Per-frame tick
void FreqModeSync::tick()
{
    if (!m_running)
        return;

    bool syncVfo = false;
    if (gui::mainWindow.getTuningMode() == tuner::TUNER_MODE_NORMAL) {
        // Suppress tuning by dragging if the VFO is synchronized.
        gui::waterfall.VFOMoveSingleClick = m_syncVfo;
        syncVfo = m_syncVfo;
    }

    bool hasNewQMXStatus = false;

    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        if (m_hasPendingStatus) {
            if (m_status.updated_with(m_pendingStatus)) {
                hasNewQMXStatus = true;
                m_status += m_pendingStatus;
            }
            m_hasPendingStatus = false;
        }
    }

    if (hasNewQMXStatus) {
        m_hasStatus = true;
        if (m_status.hasFrequency() && !(m_status.hasTransmit() && m_status.transmit)) {
            const std::int64_t rigFreq = effectiveReceiveRigFrequency(m_status);
            const double centerFreq = rigFrequencyToCenterFrequency(rigFreq, m_status);
            //flog::debug("FreqModeSync::tick(): QMX frequency updated to {}", m_status.hasFrequency() ? m_status.frequency : -1);
            // Update SDR++ IQ center if it doesn't match the cached rig frequency.
            // tuner::tune(IQ_ONLY) calls our onIqCenterChanged, which will recompute
            // the same rig frequency from the just-updated cache -> no-op, no feedback.
            if (std::llround(m_iqCenterFreq) != std::llround(centerFreq)) {
//                flog::debug("FreqModeSync::tick(): QMX frequency {}, old centerFreuqency {} new centerFrequency {}", rigFreq, m_iqCenterFreq, centerFrequency);
                tuner::tune(tuner::TUNER_MODE_IQ_ONLY, "", centerFreq);
                if (syncVfo) {
                    std::string vfoName = gui::waterfall.selectedVFO;
                    if (!vfoName.empty() && sigpath::vfoManager.vfoExists(vfoName)) {
                        double vfoAbsFreq = gui::waterfall.getCenterFrequency() + sigpath::vfoManager.getOffset(vfoName);
                        if (std::llround(vfoAbsFreq) != rigFreq)
                            tuner::tune(tuner::TUNER_MODE_NORMAL, vfoName, static_cast<double>(rigFreq));
                        gui::waterfall.setViewOffset(rigFreq - centerFreq);
                    }
                }
            }
        }
    }

    if (syncVfo) {
        // VFO sync: move SDR++ VFO to rig frequency and sync mode.
        std::string vfoName = gui::waterfall.selectedVFO;
        if (!vfoName.empty() && sigpath::vfoManager.vfoExists(vfoName) && m_status.hasFrequency()) {
            double wfCenterFreq = gui::waterfall.getCenterFrequency();
            double wfBandwidth  = gui::waterfall.getViewBandwidth();
            double vfoOffset    = sigpath::vfoManager.getOffset(vfoName);
            const std::int64_t rigFreq = effectiveReceiveRigFrequency(m_status);
            double newFreq = wfCenterFreq + vfoOffset;
            // Retune if radio frequency changed by user clicking on the waterfall.
            bool retune = std::llround(newFreq) != rigFreq;
            if (!retune) {
                // Check whether the user dragged waterfall within the QMX IQ IF range.
                // Calculate the optimum waterfall view offset: Ideally the offset would align with the rig frequency,
                // but if the zoom level is not sufficient, this is not possible.
                if (wfBandwidth <= 24e3) {
                    if (double viewOffset = gui::waterfall.getViewOffset(); abs(vfoOffset - viewOffset) > 0.5) {
                        // Just retune to rig frequency if the bandwidth is smaller than 24 kHz, which is the max IF offset we expect.
                        newFreq = wfCenterFreq + viewOffset;
                        retune = true;
                    }
                }
                else {
                    double wfHigh = gui::waterfall.getViewOffset() + 0.5 * wfBandwidth; 
                    if (wfHigh < 24e3 - 0.5) {
                        // Not the whole waterfall is shown, the right edge of the waterfall shall be visible.
                        newFreq = wfCenterFreq + wfHigh - qmxRigToIqOffset(m_status);
                        retune = true;
                    }
                }
            }
            if (retune) {
                tuner::tune(tuner::TUNER_MODE_IQ_ONLY, "", rigFrequencyToCenterFrequency(newFreq, m_status));
                // The line above called our onIqCenterChanged, which will set TUNER_MODE_NORMAL.
                //                tuner::tune(tuner::TUNER_MODE_NORMAL, vfoName, vfoAbsFreq);
                wfCenterFreq = gui::waterfall.getCenterFrequency();
                gui::waterfall.setViewOffset(newFreq - wfCenterFreq);
                gui::freqSelect.setFrequency(wfCenterFreq + sigpath::vfoManager.getOffset(vfoName));
            }
        }
        // Sync mode: QMX -> SDR++ radio.
        if (m_status.hasMode() && !vfoName.empty() && core::modComManager.getModuleName(vfoName) == "radio") {
            int targetMode = qmxModeToRadioIface(m_status.mode);
            if (targetMode >= 0) {
                int currentRadioMode = -1;
                core::modComManager.callInterface(vfoName, RADIO_IFACE_CMD_GET_MODE, NULL, &currentRadioMode);
                if (currentRadioMode != targetMode) {
                    core::modComManager.callInterface(vfoName, RADIO_IFACE_CMD_SET_MODE, &targetMode, NULL);
                    m_lastModeSentToQmx = targetMode;
                }
            }
        }
    }
}