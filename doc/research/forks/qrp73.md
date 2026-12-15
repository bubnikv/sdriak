# qrp73/SDRPP

Review date: 2026-07-06, https://github.com/qrp73/SDRPP.

## What the fork is

A receiver-quality and file-handling fork based on SDR++ 1.1.0, still active
(last commit 2026-05-22, ~1,655 commits). It adds no hardware we lack. Since it
forked at 1.1.0, nothing merges cleanly; everything is an adapt-and-port job.
GPL-3.0, compatible with ours. Credited in the readme and changelog.

## Ported (2026-07-07)

| feature | what we took | how ours differs |
|---|---|---|
| Squelch hysteresis and hold | 1 dB hysteresis, hold before unmuting, `20*log10` on the amplitude mean | hold counter per instance (theirs is a `static`), hold sized in samples from the samplerate |
| Manual/auto AGC for SSB, CW, AM, DSB | AGC checkbox and gain slider; AM gets Off/Carrier/Audio | demodulator `init()` signatures unchanged; AGC applied by setters |
| File source formats | RF64, WAVE_FORMAT_EXTENSIBLE, float 32/64, 8–32-bit PCM, broken-header recovery | rewritten worker without VLAs; their remaining-bytes math and chunk handling fixed; no play-position slider, loop checkbox or real-time pacing |
| Recorder FLAC and 24-bit PCM | FLAC container, `SAMP_TYPE_INT24` | encoder behind an opaque pointer, buffer allocated once, symmetric float-to-int scaling in double |
| Level meter | `ImGui::LevelMeter` with peak hold and dB/SNR readout in place of the SNR bar | readout inside the widget, empty meter without a VFO |
| FFT windows and unity gain | Blackman-Harris 7, seven selectable windows, window sum normalised to 1 | one `IQFrontEnd::genFFTWindow`; their odd-size overrun fixed; window stored by name |

Not adopted: MP3/LAME (the recorder uses Opus instead), and the 1M FFT size
(the waterfall history would exceed 1 GiB).

## Not worth it or already covered

- **KiwiSDR map browser.** We have the remote-receiver browser in `gui/remote/`.
- **SDL2 / OpenGL ES headless backend** for the Raspberry Pi: platform work
  outside our Windows/Android focus.
- **`hpsdr_source`:** we have `hermes_source`.
- **RTL-SDR sample conversion:** `-127.5` against `-127.4`, negligible.
- **7-segment frequency font, SDR#/SpectraVue palettes, antialiasing
  setting:** cosmetic; the palettes are trivial config files if wanted.
- **Waterfall zoom and mouse-click-leak fixes:** entangled with their 1.1.0
  waterfall; check per fix whether 1.2.x already has it.
- **Frequency manager LO save:** conflicts with our frequency manager changes;
  minor.
