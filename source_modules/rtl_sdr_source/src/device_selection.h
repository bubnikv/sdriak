#pragma once

#include <cassert>
#include <string>
#include <utility>

namespace rtl_sdr_source {

class DeviceSelection {
public:
    enum class PreferenceAction {
        Preserve,
        RememberActive
    };

    void restorePreference(std::string key) {
        preferredDeviceKey = std::move(key);
    }

    void setActive(int id, std::string key, PreferenceAction preferenceAction) {
        assert(id >= 0);
        assert(!key.empty());

        activeDeviceId = id;
        activeDeviceKey = std::move(key);
        if (preferenceAction == PreferenceAction::RememberActive) {
            preferredDeviceKey = activeDeviceKey;
        }
    }

    void clearActive() {
        activeDeviceKey.clear();
        activeDeviceId = -1;
    }

    bool hasActive() const {
        return activeDeviceId >= 0;
    }

    const std::string& preferredKey() const {
        return preferredDeviceKey;
    }

    const std::string& activeKey() const {
        return activeDeviceKey;
    }

    int activeId() const {
        return activeDeviceId;
    }

private:
    std::string preferredDeviceKey;
    std::string activeDeviceKey;
    int activeDeviceId = -1;
};

}
