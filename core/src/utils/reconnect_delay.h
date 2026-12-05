#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>

// Attempts are numbered from one, including the first retry after a loss.
constexpr std::chrono::seconds reconnectDelay(std::size_t attempt) {
    using namespace std::chrono_literals;
    constexpr std::array delays{1s, 2s, 4s, 8s, 10s};
    return delays[std::clamp(attempt, std::size_t{1}, delays.size()) - 1];
}
