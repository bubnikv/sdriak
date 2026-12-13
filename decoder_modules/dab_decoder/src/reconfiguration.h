#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "dab/dab_misc_info.h"
#include "receiver.h"

namespace dab {
    class ReconfigurationTracker {
    public:
        bool update(const DAB_Misc_Info& info) {
            if (!info.ensemble_id) { return false; }
            if (info.ensemble_id != m_ensembleId) {
                m_ensembleId = info.ensemble_id;
                m_configurationCount.reset();
                m_announced = false;
            }

            // FIG 0/7 identifies the current configuration even if reception
            // missed the announcement. Use FIG 0/0 flags for ensembles that
            // have yet to provide a configuration counter.
            const bool changed = m_configurationCount
                ? (info.reconfiguration_count && info.reconfiguration_count != m_configurationCount)
                : (m_announced && info.change_flags == 0);
            if (info.reconfiguration_count) { m_configurationCount = info.reconfiguration_count; }
            m_announced = info.change_flags != 0;
            return changed;
        }

    private:
        std::optional<uint16_t> m_ensembleId;
        std::optional<uint16_t> m_configurationCount;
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
