#pragma once
#include <string>
#include <vector>
#include <signal_path/source.h>

// How the source selectors group the registered sources. Sources declare
// only what they open (SourceManager::SourceInterface); which interfaces
// count as local or network is decided here, for the desktop combo and for
// the headless server's SmGui selector alike.
namespace sourcemenu {
    enum class SourceGroup { Local, Network };

    inline SourceGroup groupOf(SourceManager::SourceInterface sourceInterface) {
        switch (sourceInterface) {
        case SourceManager::SourceInterface::NetworkClient:
            return SourceGroup::Network;
        case SourceManager::SourceInterface::LocalDevice:
        case SourceManager::SourceInterface::LocalNetworkDevice:
        case SourceManager::SourceInterface::DriverLayer:
        case SourceManager::SourceInterface::File:
        default:
            return SourceGroup::Local;
        }
    }

    inline const char* groupLabel(SourceGroup group) {
        return group == SourceGroup::Local ? "Local" : "Network";
    }

    struct GroupedSource {
        std::string name;
        SourceGroup group;
    };

    // Registered sources, the Local group first, each group alphabetical.
    std::vector<GroupedSource> groupedSources();
}
