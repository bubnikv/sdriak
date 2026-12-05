#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
// QMX Server uses ENet's dual-stack address mapping API.
#define ENET_FEATURE_ADDRESS_MAPPING
#include <enet/enet.h>

#include <mutex>
#include <stdexcept>

namespace qmxserver {
    // The vendored ENet implementation shares platform socket callbacks
    // across its hosts. Keep them initialized until the last host closes.
    class EnetRuntime {
    public:
        EnetRuntime() {
            auto& state = runtime();
            std::lock_guard lock(state.mutex);
            if (state.users == 0 && enet_initialize() != 0) {
                throw std::runtime_error("Could not initialize ENet");
            }
            ++state.users;
        }
        ~EnetRuntime() {
            auto& state = runtime();
            std::lock_guard lock(state.mutex);
            if (--state.users == 0) { enet_deinitialize(); }
        }
        EnetRuntime(const EnetRuntime&) = delete;
        EnetRuntime& operator=(const EnetRuntime&) = delete;

    private:
        struct State {
            std::mutex mutex;
            unsigned users = 0;
        };

        static State& runtime() {
            // A retiring SourceSession may still close its host at app exit.
            static auto* const state = new State;
            return *state;
        }
    };
}
