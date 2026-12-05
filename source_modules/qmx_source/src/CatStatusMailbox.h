#pragma once

#include <qmx/QmxDevice.h>
#include <utils/latest_value.h>

#include <atomic>

// The CAT poller publishes complete snapshots. The owner can suppress a
// superseded field while keeping the other fields from the same snapshot.
class CatStatusMailbox {
public:
    using Read = LatestValue<qmx::QmxStatus>::Read;

    void publish(const qmx::QmxStatus& status) {
        // Announce the sequence before publishing so suppression also covers
        // a callback that has entered but has yet to fill the mailbox.
        delivered.store(status.sequence, std::memory_order_release);
        pending.publish(status);
    }

    Read poll(qmx::QmxStatus& status) {
        const auto read = pending.poll(status);
        if (read != Read::Updated) { return read; }
        if (ignoreFrequencyThrough && status.sequence <= ignoreFrequencyThrough) {
            status.clearFlag(qmx::QmxStatusFlag::Frequency);
        }
        if (ignoreModeThrough && status.sequence <= ignoreModeThrough) {
            status.clearFlag(qmx::QmxStatusFlag::Mode);
        }
        return read;
    }

    void suppressFrequency() { ignoreFrequencyThrough = delivered.load(std::memory_order_acquire); }
    void suppressMode() { ignoreModeThrough = delivered.load(std::memory_order_acquire); }

    // Called with the CAT poller stopped.
    void clear() {
        pending.clear();
        delivered.store(0, std::memory_order_relaxed);
        ignoreFrequencyThrough = ignoreModeThrough = 0;
    }

private:
    LatestValue<qmx::QmxStatus> pending;
    std::atomic<uint64_t> delivered{0};
    uint64_t ignoreFrequencyThrough = 0;
    uint64_t ignoreModeThrough = 0;
};
