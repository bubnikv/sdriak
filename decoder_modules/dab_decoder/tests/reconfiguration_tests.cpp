// A service moves to another subchannel in a multiplex reconfiguration.
// Feeds FIBs through the patched FIG processor and handler: the announcement
// (FIG 0/0 with change flags, the next configuration with C/N = 1) leaves the
// current database alone, the change takes effect when the flags clear, and
// only a fresh database accepts the new mapping. Then checks that the
// receiver's service choice follows the service by ID to its new subchannel.

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

#include "dab/dab_misc_info.h"
#include "dab/database/dab_database.h"
#include "dab/database/dab_database_entities.h"
#include "dab/database/dab_database_updater.h"
#include "dab/fic/fig_processor.h"
#include "dab/radio_fig_handler.h"
#include "reconfiguration.h"

namespace {
    constexpr std::size_t kFibDataBytes = 30;
    constexpr uint8_t kChangeBoth = 0b11;
    constexpr uint8_t kOldSubchannel = 3;
    constexpr uint8_t kNewSubchannel = 5;

    void expect(bool condition, const std::string& message) {
        if (!condition) { throw std::runtime_error(message); }
    }

    // One FIB of FIGs, padded with the end marker.
    std::vector<uint8_t> fib(std::initializer_list<std::vector<uint8_t>> figs) {
        std::vector<uint8_t> out;
        for (const auto& fig : figs) { out.insert(out.end(), fig.begin(), fig.end()); }
        if (out.size() > kFibDataBytes) { throw std::logic_error("FIGs overflow the FIB"); }
        out.resize(kFibDataBytes, 0xFF);
        return out;
    }

    std::vector<uint8_t> fig0(uint8_t extension, bool next, std::vector<uint8_t> body) {
        std::vector<uint8_t> fig{uint8_t(body.size() + 1), uint8_t((next ? 0x80 : 0x00) | extension)};
        fig.insert(fig.end(), body.begin(), body.end());
        return fig;
    }

    // FIG 0/0 for ensemble D101. The occurrence change byte is present only
    // while the change flags are set.
    std::vector<uint8_t> ensembleInfo(uint8_t changeFlags, uint8_t cifLower) {
        std::vector<uint8_t> body{0xD1, 0x01, uint8_t(changeFlags << 6), cifLower};
        if (changeFlags) { body.push_back(uint8_t(cifLower + 10)); }
        return fig0(0, false, body);
    }

    // FIG 0/2: service D210 with one primary DAB+ component on a subchannel.
    std::vector<uint8_t> serviceOn(uint8_t subchannel, bool next) {
        return fig0(2, next, {0xD2, 0x10, 0x01, 0x3F, uint8_t((subchannel << 2) | 0x02)});
    }

    const ServiceComponent* primaryComponent(const DAB_Database& database) {
        for (const auto& component : database.service_components) {
            if (component.service_id.value == 0xD210 && component.component_id == 0) { return &component; }
        }
        return nullptr;
    }

    struct Fic {
        Fic() {
            handler.SetUpdater(&updater);
            handler.SetMiscInfo(&misc);
            processor.SetHandler(&handler);
        }
        void feed(const std::vector<uint8_t>& block) { processor.ProcessFIB(block); }
        int subchannel() const {
            const auto* component = primaryComponent(updater.GetDatabase());
            return component ? int(component->subchannel_id) : -1;
        }
        std::size_t conflicts() const { return updater.GetStatistics().nb_conflicts; }

        DAB_Database_Updater updater;
        DAB_Misc_Info misc;
        Radio_FIG_Handler handler;
        FIG_Processor processor;
    };

    void testAnnouncedMove() {
        Fic current;
        dab::ReconfigurationTracker tracker;
        current.feed(fib({ensembleInfo(0, 1), serviceOn(kOldSubchannel, false)}));
        expect(!tracker.update(current.misc.change_flags), "no change without an announcement");
        expect(current.subchannel() == kOldSubchannel, "service starts on its old subchannel");
        const std::size_t conflicts = current.conflicts();

        // The announcement: FIG 0/0 with the occurrence change byte and the
        // next configuration, alongside the current one.
        for (uint8_t cif = 2; cif < 6; ++cif) {
            current.feed(fib({ensembleInfo(kChangeBoth, cif), serviceOn(kNewSubchannel, true), serviceOn(kOldSubchannel, false)}));
            expect(current.misc.change_flags == kChangeBoth, "the five-byte FIG 0/0 publishes the change flags");
            expect(!tracker.update(current.misc.change_flags), "an announced change has not taken effect yet");
        }
        expect(current.subchannel() == kOldSubchannel, "the next configuration stays out of the current one");
        expect(current.conflicts() == conflicts, "the next configuration causes no conflicts");

        // The change takes effect: the flags clear and the current
        // configuration carries the new mapping.
        const auto changed = fib({ensembleInfo(0, 12), serviceOn(kNewSubchannel, false)});
        current.feed(changed);
        expect(tracker.update(current.misc.change_flags), "the change takes effect when the flags clear");
        expect(!tracker.update(current.misc.change_flags), "the change is reported once");

        // DAB-Radio's database keeps the first mapping it saw, which is why
        // the receiver rebuilds BasicRadio at this point.
        expect(current.subchannel() == kOldSubchannel && current.conflicts() > conflicts,
               "the old database rejects the new mapping");
        Fic rebuilt;
        rebuilt.feed(changed);
        expect(rebuilt.subchannel() == kNewSubchannel, "a fresh database takes the new mapping");
    }

    dab::Service service(uint32_t id, int subchannel) {
        dab::Service entry;
        entry.id = id;
        entry.subchannel = subchannel;
        return entry;
    }

    void testServiceChoice() {
        constexpr uint32_t kPlaying = 0xD210, kOther = 0xD220, kSaved = 0xD230;
        const std::vector<dab::Service> beforeListed{service(kOther, 7)};
        const std::vector<dab::Service> moved{service(kOther, 7), service(kPlaying, kNewSubchannel)};

        // Right after the rebuild the playing service is not listed yet.
        expect(dab::chooseService({}, 0, 0, kPlaying, kPlaying) == 0, "nothing listed, nothing chosen");
        expect(dab::chooseService(beforeListed, 0, 0, kPlaying, kPlaying) == 0,
               "the kept service is awaited instead of playing another");

        const uint32_t chosen = dab::chooseService(moved, 0, 0, kPlaying, kPlaying);
        expect(chosen == kPlaying, "the kept service is chosen by ID");
        expect(moved[1].subchannel == kNewSubchannel, "and plays from its new subchannel");

        expect(dab::chooseService(beforeListed, 0, 0, 0, kPlaying) == kOther, "without a kept service, the first plays");
        expect(dab::chooseService(moved, kOther, 0, kPlaying, kPlaying) == kOther, "the user's choice wins");
        const std::vector<dab::Service> withSaved{service(kSaved, 9), service(kPlaying, kNewSubchannel)};
        expect(dab::chooseService(withSaved, 0, kSaved, kPlaying, kPlaying) == kSaved,
               "the service saved for the ensemble comes before the kept one");
    }
}

int main() {
    try {
        testAnnouncedMove();
        testServiceChoice();
    }
    catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    std::printf("dab_reconfiguration_tests: all passed\n");
    return 0;
}
