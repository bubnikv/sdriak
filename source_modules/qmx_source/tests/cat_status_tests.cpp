#include "CatStatusMailbox.h"
#include <signal_path/signal_path.h>

#include <cstdlib>
#include <iostream>
#include <thread>

namespace {
    using Read = CatStatusMailbox::Read;

    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    qmx::QmxStatus reading(uint64_t sequence) {
        qmx::QmxStatus status;
        status.sequence = sequence;
        status.flags = qmx::QmxStatusFlag::Frequency | qmx::QmxStatusFlag::Mode | qmx::QmxStatusFlag::Transmit;
        status.frequency = 7000000 + sequence;
        status.mode = qmx::QmxMode::CW;
        status.transmit = sequence % 2 != 0;
        return status;
    }
}

int main() {
    CatStatusMailbox mailbox;
    qmx::QmxStatus received;
    check(mailbox.poll(received) == Read::Empty, "Expected a new mailbox to be empty");
    std::thread cat([&] {
        for (uint64_t sequence = 1; sequence <= 5001; ++sequence) {
            auto status = reading(sequence);
            sigpath::setTransmitActive(status.transmit);
            mailbox.publish(status);
        }
    });
    cat.join();
    // A DSP block starting mid-TX can observe the active state immediately.
    check(sigpath::isTransmitting(), "The current TX state was lost without a subscriber");
    mailbox.suppressFrequency();
    check(mailbox.poll(received) == Read::Updated && received.sequence == 5001 && !received.hasFrequency() &&
          received.hasMode() && received.hasTransmit() && received.transmit, "A stale tune suppressed unrelated fields");

    mailbox.publish(reading(5002));
    mailbox.suppressMode();
    check(mailbox.poll(received) == Read::Updated && received.hasFrequency() && !received.hasMode() &&
          received.frequency == 7005002, "The frequency field failed to recover on a newer CAT report");
    mailbox.publish(reading(5003));
    check(mailbox.poll(received) == Read::Updated && received.hasFrequency() && received.hasMode(),
          "A fresh CAT report stayed masked");

    mailbox.publish(reading(5004));
    mailbox.suppressFrequency();
    mailbox.clear();
    sigpath::setTransmitActive(false);
    check(mailbox.poll(received) == Read::Empty && !sigpath::isTransmitting(),
          "A stopped source retained its last CAT or TX state");

    mailbox.publish(reading(1));
    check(mailbox.poll(received) == Read::Updated && received.hasFrequency() && received.hasMode() && received.sequence == 1,
          "The replacement poller inherited a stale sequence boundary");
}
