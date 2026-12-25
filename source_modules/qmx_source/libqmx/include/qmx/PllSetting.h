#pragma once

#include <cstdint>

namespace qmx {

    // Synthesizer registers as reported by "PL;": LO = 25 MHz * (a + b / c) / n
    struct PllSetting {
        std::int32_t n = 0;
        std::int32_t a = 0;
        std::int32_t b = 0;
        std::int32_t c = 1;

        bool valid() const { return n > 0 && a > 0 && b >= 0 && c > 0; }
        double loHz() const { return 25e6 * (a + double(b) / c) / n; }
        bool operator==(const PllSetting& o) const { return n == o.n && a == o.a && b == o.b && c == o.c; }
        bool operator!=(const PllSetting& o) const { return !(*this == o); }
    };
}
