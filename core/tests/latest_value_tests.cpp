#include <utils/latest_value.h>

#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace {
    struct Reading {
        int number = 0;
        std::string serial;
        std::string auxiliary;
    };

    struct Gate {
        std::mutex mutex;
        std::condition_variable wake;
        bool held = false;
        bool release = false;
    };

    struct ContendedReading {
        int value = 0;
        Gate* gate = nullptr;

        friend void swap(ContendedReading& before, ContendedReading& incoming) {
            if (auto* gate = incoming.gate) {
                std::unique_lock lock(gate->mutex);
                gate->held = true;
                gate->wake.notify_one();
                gate->wake.wait(lock, [gate] { return gate->release; });
            }
            std::swap(before.value, incoming.value);
            std::swap(before.gate, incoming.gate);
        }
    };

    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }
}

int main() {
    LatestValue<Reading> latest;
    Reading displayed;
    latest.publish({1, "old", ""});
    latest.publish({2, "new", ""});
    check(latest.tryTake(displayed) && displayed.number == 2 && displayed.serial == "new",
          "A consumer should get the latest complete publication");
    check(!latest.tryTake(displayed) && displayed.number == 2, "A missed sample should preserve the display");

    latest.publish({3, "previous session", ""});
    latest.clear();
    check(!latest.tryTake(displayed), "A cleared session left a pending publication");

    constexpr int Count = 20000;
    std::atomic<bool> finished{false};
    std::thread writer([&] {
        for (int i = 1; i <= Count; ++i) {
            const auto text = std::to_string(i);
            latest.publish({i, std::string(80, 'S') + text, std::string(160, 'A') + text});
        }
        finished.store(true, std::memory_order_release);
    });

    int last = 0;
    const auto consume = [&] {
        if (!latest.tryTake(displayed)) { return; }
        const auto text = std::to_string(displayed.number);
        check(displayed.number > last && displayed.serial == std::string(80, 'S') + text &&
              displayed.auxiliary == std::string(160, 'A') + text, "Reader saw mixed or stale fields");
        last = displayed.number;
    };
    while (!finished.load(std::memory_order_acquire)) {
        consume();
        std::this_thread::yield();
    }
    writer.join();
    consume();
    check(last == Count, "Producer finished but the last record was lost");

    LatestValue<ContendedReading> contended;
    using Read = decltype(contended)::Read;
    ContendedReading sample;
    Gate gate;
    contended.publish({1, nullptr});
    std::thread stalled([&] { contended.publish({2, &gate}); });
    {
        std::unique_lock lock(gate.mutex);
        gate.wake.wait(lock, [&] { return gate.held; });
        check(contended.poll(sample) == Read::Busy, "Contention looked like an empty mailbox");
        gate.release = true;
    }
    gate.wake.notify_one();
    stalled.join();
    check(contended.poll(sample) == Read::Updated && sample.value == 2,
          "The pending publication was lost while the owner yielded");
    check(contended.poll(sample) == Read::Empty, "Delivery left an update pending");
}
