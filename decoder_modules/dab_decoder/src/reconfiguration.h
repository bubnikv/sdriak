#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "receiver.h"

namespace dab {
    // Follows the FIG 0/0 change flags. A multiplex reconfiguration is
    // announced with non-zero flags for some seconds and takes effect when the
    // flags return to zero (EN 300 401 clause 6.5).
    class ReconfigurationTracker {
    public:
        // Returns true on the frame where an announced change takes effect.
        bool update(uint8_t changeFlags) {
            const bool effective = m_announced && changeFlags == 0;
            m_announced = changeFlags != 0;
            return effective;
        }

    private:
        bool m_announced = false;
    };

    // Picks the service to play by ID. The user's choice comes first, then
    // the one saved for the ensemble, then the one kept across a
    // reconfiguration, then whatever already plays. While a kept service is
    // not listed yet the receiver waits for it instead of playing another;
    // otherwise it falls back to the first service. Returns 0 for none.
    inline uint32_t chooseService(const std::vector<Service>& services, uint32_t requested, uint32_t preferred,
                                  uint32_t kept, uint32_t current) {
        const auto listed = [&](uint32_t id) {
            return id != 0 && std::any_of(services.begin(), services.end(), [id](const Service& service) {
                return service.id == id;
            });
        };
        for (const uint32_t id : {requested, preferred, kept, current}) {
            if (listed(id)) { return id; }
        }
        if (kept != 0 || services.empty()) { return 0; }
        return services.front().id;
    }
}
