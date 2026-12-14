#pragma once

#include <cstring>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace source_controls {
    using Value = std::variant<std::string, int, bool>;

    struct StartupControl {
        std::string id;
        std::string label;
        Value value;
        // Integer limits, or the maximum byte length of a string.
        int min = 0;
        int max = 0;
        std::vector<std::string> prerequisites;
    };

    inline bool validEndpointHost(std::string_view host) {
        return !host.empty() && host.find_first_of(" \t\r\n") == std::string_view::npos &&
               host.find('\0') == std::string_view::npos;
    }

    inline bool validEndpointPort(int port) {
        return port >= 1 && port <= 65535;
    }

    template <size_t HostCapacity>
    const char* applyEndpointControl(const std::string& id, const Value& value, const char* hostId, const char* portId,
                                     char (&hostname)[HostCapacity], int& port) {
        if (id == hostId) {
            const auto* host = std::get_if<std::string>(&value);
            if (!host || host->size() >= HostCapacity || !validEndpointHost(*host)) {
                return "Enter a host name or IP address";
            }
            std::memcpy(hostname, host->c_str(), host->size() + 1);
        }
        else if (id == portId) {
            const auto* number = std::get_if<int>(&value);
            if (!number || !validEndpointPort(*number)) { return "Port must be between 1 and 65535"; }
            port = *number;
        }
        else { return "The selected source does not have this startup control"; }
        return "";
    }
}
