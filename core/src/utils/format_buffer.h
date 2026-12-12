#pragma once
#include <cstddef>
#include <utility>
#include <fmt/format.h>

namespace utils {
    // Formats into a fixed char array without allocating. Output that does
    // not fit is cut; the array is always terminated. Returns the array.
    template <std::size_t N, typename... Args>
    inline char* formatTo(char (&buf)[N], fmt::format_string<Args...> fmt, Args&&... args) {
        static_assert(N > 0, "buffer must hold the terminator");
        const auto result = fmt::format_to_n(buf, N - 1, fmt, std::forward<Args>(args)...);
        *result.out = '\0';
        return buf;
    }
}
