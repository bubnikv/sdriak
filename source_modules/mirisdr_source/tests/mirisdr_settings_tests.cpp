#include "legacy_settings.h"
#include "test_support.h"

int main() {
    return test_support::run("mirisdr_settings_tests", [] {
        using mirisdr_source::savedBandwidthHz;
        using test_support::expect;

        expect(savedBandwidthHz({{"bandwidth", 3}, {"devset_autogain", true}}) == 1536000,
            "cropinghigh index 3 should be 1.536 MHz");
        expect(savedBandwidthHz({{"bandwidth", 3}, {"gain_bb", 0}}) == 6000000,
            "ericek111 index 3 should be 6 MHz");
        expect(savedBandwidthHz({{"bandwidth", 0}, {"biasTee", false}}) == 14000000,
            "ericek111 index 0 should be 14 MHz");
        expect(savedBandwidthHz({{"bandwidth", 3}, {"gain", 0}}) == 0,
            "an ambiguous SDRPPClean/SDRMinusMinus profile should use Auto");
        expect(savedBandwidthHz({{"bandwidth", 3}}) == 0,
            "an index by itself should use Auto");
        expect(savedBandwidthHz({{"bandwidth", 3}, {"devset_hwf", true}, {"gain_bb", 0}}) == 0,
            "conflicting legacy profiles should use Auto");
        expect(savedBandwidthHz({{"bandwidth", 8}, {"devset_autogain", true}}) == 0,
            "an out-of-range index should use Auto");
        expect(savedBandwidthHz({{"bandwidth", 3.5}, {"gain_bb", 0}}) == 0,
            "a fractional index should use Auto");
        expect(savedBandwidthHz({{"bandwidthHz", 200000}, {"bandwidth", 3}, {"gain_bb", 0}}) == 200000,
            "an explicit bandwidth should take precedence over a legacy index");
        expect(savedBandwidthHz({{"bandwidthHz", 0}, {"bandwidth", 3}, {"gain_bb", 0}}) == 0,
            "a saved Auto selection should take precedence over a legacy index");
    });
}
