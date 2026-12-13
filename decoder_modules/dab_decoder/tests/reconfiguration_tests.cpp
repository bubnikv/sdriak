// A service moves to another subchannel in a multiplex reconfiguration.
// Feed FIBs through the patched FIG processor and handler, checking both
// legacy announcements and recovery from a missed announcement via FIG 0/7.

#include <algorithm>
#include <array>
#include <chrono>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "dab/algorithms/additive_scrambler.h"
#include "dab/algorithms/crc.h"
#include "dab/constants/puncture_codes.h"
#include "dab/dab_misc_info.h"
#include "dab/database/dab_database.h"
#include "dab/database/dab_database_entities.h"
#include "dab/database/dab_database_updater.h"
#include "dab/fic/fig_processor.h"
#include "dab/radio_fig_handler.h"
#include "ofdm/dab_mapper_ref.h"
#include "ofdm/dab_ofdm_params_ref.h"
#include "ofdm/dab_prs_ref.h"
#include "ofdm/ofdm_modulator.h"
#include "reconfiguration.h"
#include "viterbi/convolutional_encoder_shift_register.h"

namespace {
    constexpr std::size_t kFibDataBytes = 30;
    constexpr uint8_t kChangeBoth = 0b11;
    constexpr uint16_t kEnsembleId = 0xD101;
    constexpr uint16_t kServiceId = 0xD210;
    constexpr uint8_t kSwitchCif = 24;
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

    // FIG 0/0. The occurrence change byte is present while a change is announced.
    std::vector<uint8_t> ensembleInfo(uint8_t changeFlags, uint8_t cifLower, uint16_t ensembleId = kEnsembleId) {
        std::vector<uint8_t> body{uint8_t(ensembleId >> 8), uint8_t(ensembleId), uint8_t(changeFlags << 6), cifLower};
        if (changeFlags) { body.push_back(kSwitchCif); }
        return fig0(0, false, body);
    }

    // FIG 0/2: service D210 with one primary DAB+ component on a subchannel.
    std::vector<uint8_t> serviceOn(uint8_t subchannel, bool next) {
        return fig0(2, next, {uint8_t(kServiceId >> 8), uint8_t(kServiceId), 0x01, 0x3F,
                              uint8_t((subchannel << 2) | 0x02)});
    }

    // FIG 0/7: one service and the ten-bit configuration counter.
    std::vector<uint8_t> configurationInfo(uint16_t count, bool next = false) {
        return fig0(7, next, {uint8_t(0x04 | (count >> 8)), uint8_t(count)});
    }

    const ServiceComponent* primaryComponent(const DAB_Database& database) {
        for (const auto& component : database.service_components) {
            if (component.service_id.value == kServiceId && component.component_id == 0) { return &component; }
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

    void testAnnouncedMoveWithoutCounter() {
        Fic current;
        dab::ReconfigurationTracker tracker;
        current.feed(fib({ensembleInfo(0, 0), serviceOn(kOldSubchannel, false)}));
        expect(!tracker.update(current.misc), "no change without an announcement");
        expect(current.subchannel() == kOldSubchannel, "service starts on its old subchannel");
        const std::size_t conflicts = current.conflicts();

        // The announcement: FIG 0/0 with the occurrence change byte and the
        // next configuration, alongside the current one.
        for (uint8_t cif = 4; cif < kSwitchCif; cif += 4) {
            current.feed(fib({ensembleInfo(kChangeBoth, cif), serviceOn(kNewSubchannel, true), serviceOn(kOldSubchannel, false)}));
            expect(current.misc.change_flags == kChangeBoth, "the five-byte FIG 0/0 publishes the change flags");
            expect(!tracker.update(current.misc), "an announced change has not taken effect yet");
        }
        expect(current.subchannel() == kOldSubchannel, "the next configuration stays out of the current one");
        expect(current.conflicts() == conflicts, "the next configuration causes no conflicts");

        // The change takes effect: the flags clear and the current
        // configuration carries the new mapping.
        const auto changed = fib({ensembleInfo(0, kSwitchCif), serviceOn(kNewSubchannel, false)});
        current.feed(changed);
        expect(tracker.update(current.misc), "without a configuration counter, clearing the flags triggers recovery");
        expect(!tracker.update(current.misc), "the change is reported once");

        // DAB-Radio's database keeps the first mapping it saw, which is why
        // the receiver rebuilds BasicRadio at this point.
        expect(current.subchannel() == kOldSubchannel && current.conflicts() > conflicts,
               "the old database rejects the new mapping");
        Fic rebuilt;
        rebuilt.feed(changed);
        expect(rebuilt.subchannel() == kNewSubchannel, "a fresh database takes the new mapping");
    }

    void testAnnouncedMoveWithCounter() {
        constexpr uint16_t oldCount = 42;
        constexpr uint16_t newCount = 43;
        Fic current;
        dab::ReconfigurationTracker tracker;
        current.feed(fib({ensembleInfo(0, 0), configurationInfo(oldCount), serviceOn(kOldSubchannel, false)}));
        expect(!tracker.update(current.misc), "the first counter establishes a baseline");

        current.feed(fib({ensembleInfo(kChangeBoth, 4), configurationInfo(oldCount), configurationInfo(newCount, true),
                          serviceOn(kNewSubchannel, true)}));
        expect(current.misc.reconfiguration_count == oldCount, "next FIG 0/7 cannot advance the current counter");
        expect(current.subchannel() == kOldSubchannel && !tracker.update(current.misc),
               "next configuration announcements leave the current mapping in place");

        const auto changed = fib({ensembleInfo(0, kSwitchCif), configurationInfo(newCount), serviceOn(kNewSubchannel, false)});
        current.feed(changed);
        expect(tracker.update(current.misc), "the flag transition and new count report one change");
        Fic rebuilt;
        expect(!tracker.update(rebuilt.misc), "missing FIC after a rebuild does not clear the counter baseline");
        rebuilt.feed(changed);
        expect(!tracker.update(rebuilt.misc), "the same new counter does not trigger a second rebuild");
    }

    dab::Service service(uint32_t id, int subchannel) {
        dab::Service entry;
        entry.id = id;
        entry.subchannel = subchannel;
        return entry;
    }

    // Encode the four Mode I CIFs. The first FIB contains the test ensemble
    // and service, and the remaining FIBs contain only the end marker.
    std::vector<uint8_t> encodeFic(uint16_t count, uint8_t subchannel) {
        constexpr uint8_t polynomials[] = {109, 79, 83, 109};
        CRC_Calculator<uint16_t> crc(0x1021);
        crc.SetInitialValue(0xffff);
        crc.SetFinalXORValue(0xffff);
        AdditiveScrambler scrambler;
        scrambler.SetSyncword(0xffff);
        // FIG 0/1 describes a 48 CU audio subchannel at EEP 3-A.
        const auto payload = fib({ensembleInfo(0, 0), configurationInfo(count),
                                  fig0(1, false, {uint8_t(subchannel << 2), 0, 0x88, 48}),
                                  serviceOn(subchannel, false)});
        const auto padding = fib({});
        std::vector<uint8_t> output;
        for (int cif = 0; cif < 4; ++cif) {
            std::array<uint8_t, 3 * 32> group{};
            for (int index = 0; index < 3; ++index) {
                const auto& block = cif == 0 && index == 0 ? payload : padding;
                auto dest = group.begin() + index * 32;
                std::copy(block.begin(), block.end(), dest);
                const auto check = crc.Process(block);
                dest[30] = uint8_t(check >> 8);
                dest[31] = uint8_t(check);
            }
            ConvolutionalEncoder_ShiftRegister<uint16_t> encoder(7, 4, polynomials);
            scrambler.Reset();
            std::array<uint8_t, (group.size() + 1) * 4> coded{};
            for (std::size_t i = 0; i < group.size(); ++i) {
                encoder.consume_byte(group[i] ^ scrambler.Process(), &coded[i * 4]);
            }
            encoder.consume_byte(0, &coded[group.size() * 4]);

            std::size_t offset = 0;
            const auto appendPunctured = [&](tcb::span<const uint8_t> keep, std::size_t total) {
                for (std::size_t i = 0; i < total / 4; ++i) {
                    for (unsigned j = 0; j < keep[i % keep.size()]; ++j) {
                        const auto k = offset + j;
                        output.push_back((coded[k / 8] >> (k % 8)) & 1);
                    }
                    offset += 4;
                }
            };
            appendPunctured(GetPunctureCode(16), 128 * 21);
            appendPunctured(GetPunctureCode(15), 128 * 3);
            appendPunctured(PI_X, 24);
        }
        return output;
    }

    std::vector<std::complex<float>> modulateFrame(
        OFDM_Modulator& mod, const OFDM_Params& params, const std::vector<int>& mapper,
        uint16_t count, uint8_t subchannel) {
        const auto fic = encodeFic(count, subchannel);
        const auto carriers = params.nb_data_carriers;
        const auto dataBytes = carriers / 4;
        std::vector<uint8_t> data((params.nb_frame_symbols - 1) * dataBytes);
        // The demodulator conjugates the phase difference and takes the
        // negative of each component to obtain the soft bits.
        constexpr uint8_t phases[] = {2, 1, 3, 0};
        for (std::size_t symbol = 0; symbol < fic.size() / (2 * carriers); ++symbol) {
            auto* bytes = data.data() + symbol * dataBytes;
            const auto* bits = fic.data() + symbol * 2 * carriers;
            for (std::size_t logical = 0; logical < carriers; ++logical) {
                const std::size_t physical = mapper[logical];
                const uint8_t phase = phases[(bits[logical] << 1) | bits[logical + carriers]];
                bytes[physical / 4] |= phase << (2 * (physical % 4));
            }
        }
        std::vector<std::complex<float>> iq(params.nb_null_period + params.nb_symbol_period * params.nb_frame_symbols);
        expect(mod.ProcessBlock(iq, data), "could not modulate a Mode I frame");
        for (auto& sample : iq) { sample *= 1.0f / 64; }
        return iq;
    }

    void feedIq(dab::Receiver& receiver, const std::vector<std::complex<float>>& iq, int repeats) {
        for (int pass = 0; pass < repeats; ++pass) {
            for (std::size_t i = 0; i < iq.size(); i += 16384) {
                receiver.process(iq.data() + i, std::min<std::size_t>(16384, iq.size() - i));
            }
        }
    }

    void expectSelectedSubchannel(const dab::Receiver& receiver, int subchannel) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        do {
            const auto reception = receiver.reception();
            const auto service = std::find_if(reception.services.begin(), reception.services.end(),
                [subchannel](const dab::Service& entry) {
                    return entry.id == kServiceId && entry.subchannel == subchannel;
                });
            if (reception.selected == kServiceId && service != reception.services.end()) { return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error("receiver did not select service D210 on subchannel " + std::to_string(subchannel));
    }

    void testMissedAnnouncement() {
        const auto params = get_DAB_OFDM_params(1);
        std::vector<std::complex<float>> prs(params.nb_fft);
        get_DAB_PRS_reference(1, prs);
        std::vector<int> mapper(params.nb_data_carriers);
        get_DAB_mapper_ref(mapper, params.nb_fft);
        OFDM_Modulator mod(params, prs);
        const auto before = modulateFrame(mod, params, mapper, 1023, kOldSubchannel);
        const auto after = modulateFrame(mod, params, mapper, 0, kNewSubchannel);

        dab::Receiver receiver({});
        feedIq(receiver, before, 8);
        expectSelectedSubchannel(receiver, kOldSubchannel);

        // The announcement is entirely lost. Both configurations have clear
        // change flags, and wraparound makes zero the new FIG 0/7 counter.
        feedIq(receiver, std::vector<std::complex<float>>(dab::SAMPLE_RATE / 4), 8);
        feedIq(receiver, after, 12);
        expectSelectedSubchannel(receiver, kNewSubchannel);
    }

    void testCounterFollowsEnsemble() {
        Fic fic;
        dab::ReconfigurationTracker tracker;
        fic.feed(fib({ensembleInfo(0, 0), configurationInfo(42)}));
        expect(!tracker.update(fic.misc), "the first ensemble establishes a baseline");
        constexpr uint16_t otherEnsemble = 0xD102;
        fic.feed(fib({ensembleInfo(0, 0, otherEnsemble)}));
        expect(fic.misc.ensemble_id == otherEnsemble && !fic.misc.reconfiguration_count,
               "a different ensemble does not inherit the previous counter");
        expect(!tracker.update(fic.misc), "a different ensemble clears the tracking baseline");
        fic.feed(fib({ensembleInfo(0, 4, otherEnsemble), configurationInfo(5)}));
        expect(!tracker.update(fic.misc), "the other ensemble establishes its own counter baseline");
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
        testAnnouncedMoveWithoutCounter();
        testAnnouncedMoveWithCounter();
        testMissedAnnouncement();
        testCounterFollowsEnsemble();
        testServiceChoice();
    }
    catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    std::printf("dab_reconfiguration_tests: all passed\n");
    return 0;
}
