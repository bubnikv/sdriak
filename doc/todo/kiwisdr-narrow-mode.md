# KiwiSDR narrow mode: mono SSB as a narrow IQ window

Date: 2026-12-22. Status: current. Built: the converter, the client's `TUNE_NARROW`, the module's "Stream" choice
(IQ / Narrow) and the gain range-keeper (`KiwiNarrowGain`, step location in `KiwiSDRClient::handleNarrow`); open:
Auto, ADPCM, the CW decoding comparison. Part of [network-sources.md](network-sources.md),
KiwiSDR item 1.

## Why

A KiwiSDR IQ session costs the owner 49 kB/s at 12 kS/s (16-bit IQ) plus the waterfall, and takes two app slots when the
server waterfall is open. Most HF listening needs much less: CW, SSB and data modes fit in under 5 kHz. The Kiwi's mono
SSB stream carries 0–4.9 kHz of one sideband in 24 kB/s (16-bit) on one connection. Turned back into complex samples on
our side, it is a 4.8 kHz-wide IQ window with no mirror image, which the existing IQ-window machinery can place over the
VFOs like the 10 kHz one.

Measured basis (iq_waterfall_compression, `codec-survey/MEASUREMENTS.md` §1–3): 16-bit mono costs a weak signal nothing
measurable with the noise at 5 LSB rms or more; ADPCM loses 0.4 / 2.9 / 9.7 dB beside a station 30 / 40 / 50 dB
stronger; the server AGC swings a weak station 13–29 dB beside a keyed strong one; FM with ±5 kHz deviation and full AM
do not fit.

## What the server is asked

* One SND socket, as now. `SET mod=usb low_cut=100 high_cut=4900 freq=<dial>` with `dial = T − 2 500 Hz`, where `T` is
  the centre of the narrow window. The decimator is flat to 4.9 kHz from the dial and the 513-tap passband filter falls
  60 dB in about 85 Hz, so 100–4 900 Hz is clean audio: 4.8 kHz wide, centred 2 500 Hz above the dial.
* `SET compression=0` (sent already) and `SET agc=0 hang=0 thresh=… slope=… decay=… manGain=G`: a plain multiply by
  `G − 9.7 dB`, the same code for IQ and SSB. The packet S-meter is taken before the gain.
* Switching between IQ and narrow is `SET mod=iq|usb` on the open socket, no reconnect. Packets say which they are
  (flag 0x08, IQ); the client already drops packets of the other kind.

## What the client does

1. **Mono to IQ.** For each mono sample `x[n]` at the Kiwi rate `fs` (12 000 or 20 250 S/s): multiply by
   `exp(−j·2π·2 500·n/fs)`, then a low-pass FIR with its passband to ±2 350 Hz and its stopband from ±2 600 Hz. The
   result is complex at `fs`, centred on `T`, ±2.4 kHz wide. The mirror of the shifted audio lands at −5 000 Hz and
   beyond, far into the stopband. The output rate stays `fs`, so the DSP chain is not rebuilt on a switch.
   Cost: about 100 taps at 12 kS/s, negligible.
2. **The IQ window.** `iqWindowWidth()` returns 4.8 kHz (scaled with the rate like the IQ width) in narrow mode, and
   `chooseIQWindow()` places it over the VFO passbands as it does now. The send becomes `freq = T − 2 500 Hz` with
   `mod=usb`. Retune commits (`NEW_FREQ`, the 24-sample switch) and the mute around them stay as they are.
3. **Display.** Outside ±2.4 kHz the stream is empty; the local spectrum shows the window edges. The server waterfall
   stays optional, as it is today.
4. **Gain: a range-keeper, not an AGC.** A pumping gain would harm decoders that track amplitude (CW), so the
   output must keep a constant scale:
   * The client knows the gain exactly: with AGC off, `manGain=G` multiplies by `G − 9.7 dB`. It divides that back
     out, so the output is referenced to the receiver input, as the IQ stream is, whatever `G` is.
   * It knows where the gain changed. Measured live on 2026-12-22 (`sdr.mimosys.net`, v1.902, 7 000 and 10 130 kHz,
     12 dB steps, `kiwiprobe.py gain`): a new `manGain` always takes effect at a packet boundary, at sample 0 of a
     512-sample packet, without any glitch, with or without `SET reinit`. After `reinit` the RESTART flag (0x20) came
     on the step's packet in two of four steps and one packet late in the other two. So the client sends `reinit`,
     takes the boundaries before the RESTART packet and before the one ahead of it as the candidates, and picks the
     one where the packet's noise floor (a low percentile of its 512-point magnitude spectrum, which a keyed carrier
     does not move) jumps by the commanded step. It holds one packet (43 ms) before converting, so it can compensate
     the packet ahead of the flag. The amplitude does not move; only the quantisation step does, and the noise stays at
     5 LSB or more.
   * `G` changes rarely: by 6 dB when the noise rms over a few seconds leaves 5–50 LSB (at most once per 10 s), and by
     −6 dB at once when samples near full scale. In steady conditions it never changes. It starts from `manGain=30`:
     at 50 the noise on 40 and 30 m measured about 180 LSB rms (45 dB over 1 LSB), so 30 puts it near 18 LSB.
   * The packet S-meter is taken before the gain and is unaffected.
   * Fallback if the noise-floor test proves unreliable on busy bands: change `G` only inside the mute of a retune.
5. **Modes.** A per-source "Stream" choice: **IQ** (today's 10 kHz window, the default), **Narrow** (this mode, opt-in),
   and later **Auto**:
   narrow while every VFO passband fits the 4.8 kHz window, IQ otherwise; switch to IQ at once, back to narrow after
   10 s of fitting, so a short excursion costs no switch.
6. **Low traffic, later.** ADPCM mono (6 kB/s) as a labelled choice: decode with `ima_adpcm::Decoder(-32768, 32767)`,
   reset on RESTART. It waits for 1 024 bytes (about 200 ms) before sending, against about 75 ms for 16-bit.

What does not fit, so IQ stays: AM broadcast (9–10 kHz), NFM channels, DRM, FM wider than ±2.5 kHz deviation, wide
skimming and anything spanning more than 4.8 kHz.

## Tests

* Offline, fake Kiwi: a mono tone at a known audio frequency comes out as a complex tone at the expected offset from
  `T`, its mirror at least 60 dB down; the tune line is `mod=usb low_cut=100 high_cut=4900` with the dial 2 500 Hz below
  `T`; a mode switch drops the other kind's packets and commits the new window; the gain line is sent with AGC off.
* Live, on direct-address Kiwis only: one steady carrier at equal level in IQ and narrow; the image-free spectrum
  around it; then CW decoding against IQ on the same station.
* Done 2026-12-22: `kiwi_narrow_tests` (converter) and `websock_tests` "narrow mode, mono USB to IQ" (tune and AGC
  lines, a tone at the right offset and level, mirror at least 60 dB down, IQ AGC restored). Live,
  `websock_tests --kiwi-narrow sdr.mimosys.net:8074 162` (TDF carrier, tuned 1 kHz below, one session): carrier
  41.2 dB in IQ and 41.1 dB in narrow, both at +996 Hz; carrier over noise 51.2 and 52.1 dB. The gain compensation
  (30 against 50) matches IQ levels within 0.1 dB.
* Range-keeper, done 2026-12-22: `kiwi_narrow_tests` (noise-floor estimate within 1.5 dB from 3 to 200 LSB and with a
  carrier 60 dB over the noise; the decisions, hold-off and clipping rule) and `websock_tests` "narrow gain steps
  undone in the stream" (a fake Kiwi applying `manGain` at packet boundaries, RESTART on the step or one packet late:
  every output packet within 2 dB). Live, `websock_tests --kiwi-narrow-gain sdr.mimosys.net:8074 10130` (started at
  `manGain=50`): steps 50 → 44 dB (noise floor 161 LSB) and 44 → 38 dB (100 LSB) 10 s apart; the output level per
  second stayed between −42.7 and −43.1 dB for 30 s.

## Decisions (2026-12-22)

* Default: IQ, as today; Narrow is opt-in. Auto comes later, once Narrow and its gain have been used on live Kiwis.
* `ext_api` 1 receivers get no special case: the Stream choice applies; Auto picks Narrow there as anywhere else.
* Gain: the compensated range-keeper from the first release; steps located from the RESTART flag and the noise floor,
  as measured above.
