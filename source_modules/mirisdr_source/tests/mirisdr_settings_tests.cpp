#include "legacy_settings.h"
#include "rate_hints.h"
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

        using mirisdr_source::cheapRates;
        using mirisdr_source::formatRate;
        using mirisdr_source::rateRange;
        // Transfer 1 ISOC, 2 ISOC1, 3 ISOC2, 4 BULK; format 0 AUTO, 1 252_S16; bypass 0 AUTO, 1 OFF, 2 ON.
        const auto isoc = rateRange(0, false, 1, 0, 0);
        expect(isoc.lo == 1300000 && isoc.hi == 12096000, "ISOC zero IF should take 1.3 to about 12.1 MS/s");
        expect(rateRange(0, false, 2, 0, 0).hi == 4032000, "ISOC1 should stop at about 4 MS/s");
        expect(rateRange(0, false, 3, 0, 0).hi == 8064000, "ISOC2 should stop at about 8 MS/s");
        expect(rateRange(0, false, 4, 0, 0).hi == 27562500, "BULK should stop at about 27.5 MS/s");
        expect(rateRange(0, false, 4, 0, 1).hi == 15000000, "no decimation bypass should stop at 15 MS/s");
        expect(rateRange(0, false, 4, 0, 2).lo == 2600000, "the decimation bypass should start at 2.6 MS/s");
        expect(rateRange(0, false, 1, 1, 0).hi == 6048000, "ISOC with 14-bit samples should stop at 6.048 MS/s");
        const auto impossible = rateRange(0, false, 2, 1, 2);
        expect(impossible.lo == 2600000 && impossible.hi == 2016000 && impossible.empty(),
            "ISOC1 with 14-bit samples and the bypass on should leave no rate");
        expect(!isoc.empty(), "ISOC zero IF should have rates");
        expect(!rateRange(-1, false, 2, 1, 2).empty(), "an automatic IF should still reach the low IF rates");
        const auto if450 = rateRange(450000, false, 1, 0, 0);
        expect(if450.lo == 3516 && if450.hi == 1800000, "the 450 kHz IF should take 3516 S/s to 1.8 MS/s");
        expect(rateRange(450000, true, 1, 0, 0).hi == 900000, "one converter should halve the 450 kHz IF's span");
        expect(rateRange(1620000, false, 1, 0, 0).lo == 12657, "the 1620 kHz IF should start at 12657 S/s");
        expect(rateRange(2048000, false, 1, 0, 0).lo == 13201, "the 2048 kHz IF should start at 13201 S/s");
        expect(rateRange(-1, false, 1, 0, 0).lo == 3516, "an automatic IF should reach down to the 450 kHz IF's lowest");

        const auto cheap1620 = cheapRates(1620000, false);
        expect(cheap1620.size() == 8 && cheap1620.front() == 6480000 && cheap1620.back() == 50625,
            "the 1620 kHz IF should offer 6.48 MS/s down to 50625 S/s");
        const auto cheap450 = cheapRates(450000, false);
        expect(cheap450.size() == 7 && cheap450.front() == 1800000 && cheap450.back() == 28125,
            "the 450 kHz IF should offer 1.8 MS/s down to 28125 S/s");
        expect(cheapRates(450000, true).front() == 900000, "one converter should halve the cheap rates");
        expect(cheapRates(2048000, false).empty(), "the 2048 kHz IF should have no cheap rates");
        expect(cheapRates(0, false).empty(), "zero IF should have no cheap rates");

        expect(formatRate(6480000) == "6.48 MS/s", "rates from 1 MS/s should print in MS/s");
        expect(formatRate(50625) == "50.625 kS/s", "rates from 1 kS/s should print in kS/s");
        expect(formatRate(500) == "500 S/s", "lower rates should print in S/s");
    });
}
