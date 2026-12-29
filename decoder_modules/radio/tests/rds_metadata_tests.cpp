#include <rds.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    void sendBlock(rds::Decoder& decoder, uint16_t data, unsigned index) {
        constexpr uint16_t offsets[] = {0x0FC, 0x198, 0x168, 0x1B4};
        constexpr uint32_t polynomial = 0x5B9;
        const uint32_t payload = uint32_t{data} << 10;
        uint32_t remainder = payload;
        for (int bit = 25; bit >= 10; --bit) {
            if (remainder & (1u << bit)) { remainder ^= polynomial << (bit - 10); }
        }
        const uint32_t encoded = payload | (remainder ^ offsets[index]);
        std::array<uint8_t, 26> symbols{};
        for (size_t i = 0; i < symbols.size(); ++i) {
            symbols[i] = (encoded >> (25 - i)) & 1;
        }
        decoder.process(symbols.data(), static_cast<int>(symbols.size()));
    }

    void sendGroup(rds::Decoder& decoder, uint16_t pi, uint16_t flags, uint16_t third, uint16_t fourth) {
        sendBlock(decoder, pi, 0);
        sendBlock(decoder, flags, 1);
        sendBlock(decoder, third, 2);
        sendBlock(decoder, fourth, 3);
    }
}

int main() {
    using namespace std::chrono_literals;
    rds::Decoder decoder;
    rds::Metadata view;
    check(!decoder.takeMetadata(view), "An unused decoder published metadata");

    constexpr uint16_t station = 0xAF34;
    constexpr uint16_t serviceFlags = (10 << 5) | (1 << 3);
    for (int repeat = 0; repeat < 12; ++repeat) {
        sendGroup(decoder, station, serviceFlags, 0, 0x5244);     // RD
        sendGroup(decoder, station, serviceFlags | 1, 0, 0x5320); // S followed by a space
        sendGroup(decoder, station, serviceFlags | 2, 0, 0x5445); // TE
        sendGroup(decoder, station, serviceFlags | 3, 0, 0x5354); // ST
    }
    sendGroup(decoder, station, (2 << 12) | (10 << 5), 0x464D, 0x210D);
    check(decoder.takeMetadata(view), "Decoded blocks produced no snapshot");
    check(view.piCode == station && view.countryCode == 0xA && view.programRefNumber == 0x34 &&
          view.programCoverage == rds::AREA_COVERAGE_REGIONAL12, "Station identity came from different blocks");
    check(view.programType == rds::PROGRAM_TYPE_EU_POP_MUSIC && view.music &&
          view.programServiceNameFullUpdate == "RDS TEST" && view.radioTextFullUpdate.substr(0, 3) == "FM!",
          "The snapshot lost metadata as the input groups changed");
    check(!decoder.takeMetadata(view), "The same update was delivered twice");
    check(rds::Metadata::fresh(view.basicUpdated, view.basicUpdated + 4999ms) &&
          !rds::Metadata::fresh(view.basicUpdated, view.basicUpdated + 5000ms),
          "Metadata must expire even without a newer snapshot");

    sendGroup(decoder, station, serviceFlags, 0, 0x4E45); // NE
    check(decoder.takeMetadata(view) && view.programServiceName == "NES TEST" &&
          view.programServiceNameFullUpdate == "RDS TEST", "The incremental and complete service names were merged");

    sendGroup(decoder, 0x2441, serviceFlags, 0, 0x4E45);
    check(!decoder.takeMetadata(view), "A single different PI changed the station or its metadata");
    sendBlock(decoder, 0x2441, 0);
    check(decoder.takeMetadata(view) && view.piCode == 0x2441 &&
          view.typeUpdated == rds::Metadata::Clock::time_point{} && view.programServiceName.empty() &&
          view.radioText.empty(), "Metadata for the old station survived an identity change");

    sendGroup(decoder, 0x2441, serviceFlags, 0, 0x4E45);
    decoder.reset();
    check(!decoder.takeMetadata(view), "An update from before reset survived");
    return 0;
}
