# MiriSDR AGC

Plan for an automatic gain loop in `mirisdr_source` (libmirisdr-6), at
parity with the "IF AGC" of `sdrplay_source`. Nothing here is built, and
the AGC is deferred (2026-12-10).

## How SDRplay's AGC works

`sdrplay_source` has no AGC code. It fills `ctrlParams.agc` (`enable`,
`setPoint_dBfs`, `attack_ms`, `decay_ms`, `decay_delay_ms`,
`decay_threshold_dB`) and calls `sdrplay_api_Update`. The loop runs on the
host, in SDRplay's closed API: the API specification (v3.15,
`sdrplay_api_Init`) lists it in the processing chain of a thread inside the
API, after the USB read and DC offset correction and before down-conversion,
decimation and IQ imbalance correction. It measures the IQ level and writes
a new IF gain reduction (`gRdB`) to the receiver. The LNA state stays
manual. `sdrplay_api_AGC_100HZ/_50HZ/_5HZ` are fixed loop speeds;
`_CTRL_EN` uses the attack and decay parameters. `sdrplay_source` defaults
the set point to -30 dBFS (the API's own default is -60).

The receiver has no loop. The MSi2500 applies a gain write at a packet
boundary and reports the gain in force in every packet header; it has no AGC
mode. libmirisdr-6's maintainer (BertoldVdb/libmirisdr-6 issue #2,
2026-11-16): "the MSi2500 does not have a hardware AGC mode", SDRplay's AGC
is "a host computer AGC implementation. It adjusts the IF gain down when the
ADC is close to clipping", and it does not "belong in a driver, it is a
generic block that would work for any SDR."

`sdrplay_source`'s `eventCB` shows the gain the API reports
(`sdrplay_api_GainChange`: `gRdB`, `lnaGRdB`, `currGain`) on an "In force"
line, shows power overload, and acknowledges each overload event with
`sdrplay_api_Update_Ctrl_OverloadMsgAck` for the tuner the event names.

## Prior art

None found (searched 2026-12-10):

- libmirisdr-6: no AGC in the library, its tools or its SoapySDR module
  (`doc/soapysdr.md` lists it under "What it does not do"; no
  `hasGainMode`/`setGainMode`). `miri_fm` has only a "merge soft agc patch"
  to-do line inherited from rtl_fm.
- libmirisdr-4 removed its "auto gain" as "just fixed gain in fact";
  libmirisdr-5 refuses the automatic gain mode.
- ericek111/SoapyMiri (libmirisdr-5): its "Automatic" gain spreads one total
  over the stages, a fixed setting like `MIRISDR_GAIN_TOTAL`.
- The SDR++ mirisdr modules of cropinghigh, SDRMinusMinus, SDRPPClean and
  ericek111/om2lt: no gain loop; at most `mirisdr_set_tuner_gain_mode(1)`.
- sdroxide #955, sdroxide-brown #766 and OnAir #703 plan or claim
  libmirisdr-6 support and do not mention AGC.
- Programs on SoapySDR (GQRX, CubicSDR, soapy_source) have demodulator AGC
  only, which levels audio after sampling and does not protect the
  converters.

## What libmirisdr-6 offers

- `MIRISDR_GAIN_TOTAL`: one dB number, split over the stages front end
  first. `MIRISDR_GAIN_STAGES`: `amp_bypass`, `lna`, `mixer`, `mixbuffer`,
  `baseband` (0-59 dB IF gain).
- The band's ranges: `updateStageRanges()` in `mirisdr_source` probes them
  with `mirisdr_tune_check()` (planning only, no USB), giving `maxTotal`
  and the baseband ceiling.
- `mirisdr_set_change_callback()`: each `mirisdr_tune()` is reported DIRTY
  (samples from `index` on are unusable) and CLEAN (usable again, the result
  in force, `settle_us`). Calls come from the stream thread between buffers;
  indices count converter-rate samples.
- `mirisdr_set_stream_events()`: per-packet gain bits in force (`bb_gr`,
  `lna`, `mixl`, `mixbu`) and `saturate`.
- Threads: settings from one control thread only; the read callback can run
  on any thread making a USB call; nothing may block in it.
- Under direct sampling (RSPdx) the baseband gain is digital and only scales
  the samples.

## Design

A gain loop that knows nothing of the receiver, in core, so other sources
without a library AGC (Airspy, HackRF, RTL-SDR manual gain) can use it;
`mirisdr_source` is its first user.

- **Loop class** (no hardware, offline tests): fed block levels (peak and RMS
  in dBFS, clip flag) with a "measured after the last change" mark; asked on
  a tick for a gain step. Attack: cut at once by the overshoot, at least
  3 dB, on a peak over the set point plus margin or on clipping. Decay: after
  the level stays below the set point by more than the threshold for the
  decay delay, raise by about 1 dB per decay period. Bounded by the band's
  range; whole-dB steps, changed rarely.
- **Measure** in `mirisdr_source`'s writer thread (`writeIq`), not the USB
  callback. Blocks carry a change counter like `iqGeneration`; only blocks
  after the last CLEAN count.
- **Decide and apply** on the UI thread in `service()`, about 10 Hz, through
  the existing `tune()`. Re-arm on CLEAN.
- **Modes**: "IF" (default) moves only `gain.baseband` in stage mode and
  keeps LNA, mixer and preamp as set, as SDRplay's IF AGC does and with a
  steady noise figure. "Total" moves `MIRISDR_GAIN_TOTAL` over the band's
  range; it reaches further but re-splits the stages, stepping the LNA and
  noise figure.
- **Menu**: an "AGC" checkbox and mode, the parameter editor and config keys
  of `sdrplay_source` (`agc`, `agcSetPoint`, `agcAttack`, `agcDecay`,
  `agcDecayDelay`, `agcDecayThreshold`); manual gain controls disabled while
  it runs; the chosen gain on the "In force" line.
- **Off under direct sampling.** Pads stay manual.

## Risks

- Each gain change is a tune: a short glitch (marker period plus settling).
- Change indices count converter samples; buffer positions count output
  samples (`decimation`, `group_delay`). A change counter avoids mapping
  them.
- A stuck loop on a dropped CLEAN report: re-arm on a timeout too.
- Total mode near a stage boundary can hunt; needs hysteresis.

## Steps

1. Loop class in core with offline tests (simulated level, steps, clipping,
   hysteresis).
2. `mirisdr_source`: block levels in the writer thread, change callback,
   change counter.
3. `mirisdr_source`: IF mode in `service()`, menu, config keys, "In force".
4. Total mode.
5. `sdrplay_source`: handle `eventCB` (show the AGC's gain, show and
   acknowledge power overload). Separate commit.
6. Hardware test on an RSP: strong signal steps, band changes, Hi-Z,
   RSPduo tuner switch, direct sampling on an RSPdx.
