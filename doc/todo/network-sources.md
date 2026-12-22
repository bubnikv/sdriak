# Network SDR sources: integration work

Date: 2026-12-22. Status: current. Next after the compression study is handed off.

How SDRIAK should get better at the networked sources: KiwiSDR, UberSDR, OpenWebRX/OpenWebRX+, PhantomSDR+, SpyServer,
the SDRIAK server, and what to add. The receiver browser itself is in
[remote-receiver-browser.md](remote-receiver-browser.md); wire formats in `doc/research/` (kiwisdr-streams.md,
spyserver-streams.md, ubersdr.md, openwebrx.md, phantomsdr-family.md, sdrconnect.md).

## Where the codec numbers live

All codec and stream measurements are in the separate **iq_waterfall_compression** repository
(https://github.com/bubnikv/iq_waterfall_compression, locally `C:\data\src\iq_waterfall_compression`):

* `docs/recommendations.md`: the defaults, settings and UI choices the data supports, per source. **This
  drives the stream-quality settings, their UI and their defaults here.** Change a default here only together with
  that file.
* `docs/iq.md`, `docs/audio.md`, `docs/waterfall.md`, `docs/servers.md`: the measured tables, the waterfall comparison,
  what each server streams (rates, bit depths, limits, directories). `docs/method.md` explains the units and margins.
* `codecs/iq_codec/iq_codec.h`: the near-lossless IQ block codec meant for the SDRIAK server; the hardened, tested copy.
  Take it from there when the server work starts.

Do not copy tables or codec code into this repository; link to them. When a measurement here (a probe script, a
live test) produces codec or traffic figures, store them in that repository.

## Rules that stay

* Never contact `kiwisdr.com`, its proxies or forum, from the app or a script. Probe scripts refuse it
  (`scripts/probes/kiwisdr/kiwi_guard.py`). The receiver list comes from the linkfanel mirror.
* Respect each owner's limits: KiwiSDR `ext_api` (W/F and SND count as two), UberSDR's admission reply, OpenWebRX's
  ban for fast profile changes.
* One public receiver at a time in tests, with pauses.

## KiwiSDR

Done in the working tree (2026-12-21, not yet released): proxied hosts blocked (`OPT_KIWISDR_ALLOW_PROXY` off), no
`/kiwi/` retry, `/status` read before a channel is taken (offline, full, `ext_api` 0 and HTTP 403 are refusals;
`ext_api` 1 means SND only; local network not asked), waterfall 5 frames/s by default, IQ window rate × 10/12, the
late `audio_rate` retune.

Also done (2026-12-22, working tree): **"web only"** in the receiver browser. `remote::webOnlyReason()` marks
KiwiSDRs behind the kiwisdr.com proxies and those listed with `ext_api` 0; Connect, Test and the `websdr_view` pick are
refused, the reason shows in the panel and the button tooltip, map and list grey them. **"Open in browser"** opens any
receiver's web page through `weblink::open()` (`core/src/utils/web_link.h`): URLs built from the entry and checked
(http/https, host, port only), the platform call `backend::openUrl()` on a worker thread (Windows `ShellExecuteExW`,
macOS `open`, Linux `xdg-open` with fallbacks and the AppImage environment restored, Android an `ACTION_VIEW`
intent), "Copy link" when no browser starts. ImGui's links use the same path. Not yet tried on Linux, macOS or
Android.

The probe scripts `connect_one.py` and `kiwiprobe.py` (test K1) use the app path only.

The server waterfall arrives ADPCM-compressed (`SET wf_comp=1`, the Kiwi's default) and `KiwiWaterfallClient` decodes
it (`utils/proto/ima_adpcm.h`): half the receiver's upload above zoom 0, which the server sends plain. "Compressed
waterfall" in the source menu (on by default, saved as `kiwisdr_wf_compression`) asks for exact levels instead.
Checked live on `sdr.mimosys.net`.

Open, in order:

1. **Narrow mode: mono SSB as a DDC substitute.** Design: [kiwisdr-narrow-mode.md](kiwisdr-narrow-mode.md). One SND socket, `SET mod=usb`, low_cut ≥ 100 Hz, high_cut about
   5 000 Hz, station 1–4 kHz above the dial; convert the mono back to true IQ (shift −3 kHz, low-pass, 6 kS/s), so no
   mirror image. `SET agc=0 … manGain=G` (a plain multiply), `SET compression=0`. 24 kB/s instead of 49 + waterfall,
   one app slot, works with `ext_api` 1, local FFT for the waterfall. Rule: if every active VFO fits one 4.8 kHz span,
   use mono; else IQ. Keep the output at 12 kS/s either way, switch up at once and down with a delay. First live check:
   one steady carrier at equal level in both modes; then CW decoding against IQ on the same station.
   IQ stays needed for AM (9–10 kHz), NFM, DRM, wide skimming. Gain and overload: keep the noise ≥ 5 LSB; the
   packet S-meter precedes the gain, so the gain can be set automatically; `SET reinit` marks the change
   (flag 0x20). ADPCM only as the labelled low-traffic choice (`docs/recommendations.md` there); it needs a decoder and a
   state reset on RESTART.
2. **Latency:** IQ and uncompressed mono spend about 75 ms in the Kiwi, ADPCM about 200 ms; our 250 ms buffer
   dominates, 80–120 ms should do.
3. **Letter to jks** (OK1IAK, after a release with the fixes): what was fixed, offer of help, ask about the block.
   Possible pull requests later: a better codec than ADPCM (needs a BeagleBone trial; data in the other repository),
   ADPCM flushed per 512-sample block (128 ms less latency).

## UberSDR

* "IQ quality" Near-lossless (default, `min_margin=20`) or Lossless: in the working tree, tested, not yet in a
  release; try it in the GUI.
* Use the always-public `iq` (12 kS/s) as the main stream where `iq48` is not offered; untested as primary.
* Audio lossless by default, Opus only as a listening choice; the client may switch the server AGC off.
* Prefer the local FFT over spectrum v2 while IQ is open (v2 levels can be 3 dB stale).

## OpenWebRX / OpenWebRX+

* OpenWebRX+ ≥ 1.2.129 IQ: request 12 kS/s (`hd_output_rate`), untested. Show when the owner's ADPCM is on.
* **Audio for the other ~225 receivers** (older and original OpenWebRX): mono 12 kS/s, ADPCM or PCM, through the same
  mono-to-IQ part as the KiwiSDR narrow mode; for listening.
* Never change the profile in tests or by default (moves the band for others, counts toward the ban).

## PhantomSDR+, NovaSDR, FernSDR, SpyServer, SDRconnect

* PhantomSDR+: we use its KiwiSDR bridge (12 kS/s, no zoom, header bug). Native IQ (FLAC) later; ask for audio
  scale 8 when audio is used.
* NovaSDR and FernSDR: audio only, few receivers (4 and 3 on sdr-list.xyz); not worth adding now. If FernSDR is added,
  NAC3 at its highest margin.
* SpyServer: our client never requests audio; its formats are unknown (closed server). FFT about 31 kB/s.
* SDRconnect: measure it before deciding.

## SDRIAK server

* Near-lossless IQ (the OpenSpyServer-format block codec) instead of optional zstd, as `docs/recommendations.md` there gives it.
  A wire-protocol change: write the design first (compatibility with older clients, negotiation, default and
  options), then implement.
* Waterfall stays client-side; if a server waterfall is ever added, see `docs/waterfall.md` there for the codec choice.

## Stream-quality UI (all sources)

One "Stream quality" control per source with the choices that server really has, labelled with their cost and the
live kB/s; defaults and labels from `docs/recommendations.md` there. Greys out what a receiver cannot do instead of falling back
silently.
