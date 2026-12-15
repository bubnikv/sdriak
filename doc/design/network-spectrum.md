# Server-side spectrum and the IQ window

How a network source shows the remote receiver's own waterfall over a span
much wider than the IQ its link carries, and how VFOs keep working when the IQ
covers only a slice of that span. Built for KiwiSDR, UberSDR, SpyServer and
OpenWebRX+. Protocol details per receiver are in
[kiwisdr-streams.md](../research/kiwisdr-streams.md),
[ubersdr.md](../research/ubersdr.md),
[spyserver-streams.md](../research/spyserver-streams.md) and
[openwebrx.md](../research/openwebrx.md).

## Terms

| term | meaning |
|---|---|
| display domain | frequencies as the waterfall shows them: hardware frequency plus the source manager's tuning offset (converters), with Invert IQ applied |
| C | display centre, `gui::waterfall.getCenterFrequency()` |
| S | display span, the waterfall's whole bandwidth |
| IQ window | the slice of the display the IQ stream carries: centre C + W, a usable width |
| W | IQ window offset from C, display domain; 0 for a source without a window |
| marker | an input-sample index at which a change takes effect in the stream |

## Spectrum provider

A source supplies the waterfall by registering a `SpectrumProvider`
(`core/src/signal_path/spectrum_provider.h`) with
`IQFrontEnd::setSpectrumProvider()`. All provider calls are on the UI thread;
no source registers one in `--server` mode.

- **Local FFT off.** Registering unbinds `fftIn` from the IQ splitter, so the
  FFT branch costs nothing. FFT size, rate and window changes are stored and
  applied when the local FFT returns. Unregistering rebinds it and clears the
  waterfall. Either way the frame queue is emptied.
- **Frames.** The source's network thread builds `SpectrumFrame`s
  (`spectrum_frame.h`: dB bins in ascending frequency, start and span in the
  display domain, a presentation time) and pushes them with
  `IQFrontEnd::pushSpectrum()`. `placeSpectrumFrame()` maps native bins to the
  display domain: subtract the tuning offset, mirror for Invert IQ.
- **Queue.** `SpectrumQueue` is a fixed 64-slot ring (one second at 20
  rows/s with room for bursts). `push()` never blocks or allocates: it drops
  the frame if the UI holds the lock and the oldest frame when full, and
  counts both. A producer passes an `accepting` flag so a retired session
  cannot publish after the queue was cleared for its replacement. The UI pops
  only frames that are due. Frames of another size are resampled onto
  `binCount()`.
- **Levels.** Waterfall min/max are kept per provider `name()`, starting from
  `defaultLevels()` in the provider's own scale.
- **Fallback.** `available()` false makes core unregister the provider and
  return to the local FFT, showing `unavailableReason()` in the source menu.
  A provider is not registered again until the next session.

## Display span and server zoom

`core::setDisplaySpan()` sets the waterfall span to what the server confirms
(`IQFrontEnd::setDisplaySpanOverride()`); 0 means the effective sample rate.
`zoomSpans()` is a ladder of spans, widest first. With more than one rung,
`ServerZoom` (`server_zoom.h`) takes the zoom wheel, pinch and slider and
steps at most one rung per 150 ms; the source sends each span with
`requestSpan()`, quantised and rate-limited, and reports the confirmed span.
One rung leaves the local view zoom active.

## IQ window

When the IQ covers only part of the display, the source tells `VFOManager`
(`vfo_manager.h`) where it is:

- `setIQWindow(offset, width)` (UI thread): the window the source intends.
  VFOs whose passband lies outside it are marked out of window and muted.
  `IQFrontEnd::setNarrowIQ()` is set, so consumers that need the whole band
  show `ImGui::NarrowIQNotice`. `clearIQWindow()` undoes it.
- `commitIQWindowOffset(W)` (any thread): the offset the IQ samples carry from
  now on. Every VFO's DSP offset becomes its centre offset minus W. Sources
  call it from a stream-position marker, so it takes effect exactly at the
  first sample tuned to the new window. `muteAllFor(n)` hides the transient of
  the switch. The guarded overloads take a session generation and do nothing
  for a retired session.
- **Markers.** `PrebufferedLink` (`core/src/dsp/buffer/prebuffer.h`) counts
  input samples and runs a callback on its output thread right before the
  block holding a given input index is published, in prebuffer and bypass
  mode alike. A marker whose sample was dropped fires with the next published
  block. `playoutTime(index)` gives the expected time a sample leaves the
  link, which sources use for frame `presentAt`.

## Per-VFO IQ (UberSDR secondaries)

`VFOManager::routeVFOInput(name, stream, rate, offset, width)` feeds one VFO
from a stream of its own instead of the splitter, with its own window.
`commitVFOWindowOffset()` and `muteVFOFor()` are its per-stream versions;
the primary window's commits and mutes pass a routed VFO by. Routing back
with `nullptr` restores the splitter feed.

## The four providers

| source | spectrum | zoom | IQ window |
|---|---|---|---|
| KiwiSDR | W/F WebSocket, 1 024 bins | ladder 0…`zoom_cap`; a server whose frames never report zoom (PhantomSDR-Plus bridge) stays at zoom 0 | 12 or 20.25 kS/s window moved by markers |
| UberSDR | `/ws/user-spectrum`, 1 024 or 2 048 bins | continuous span | primary window plus 12 kS/s per-VFO secondaries |
| SpyServer | `FFT_IQ` stream, 2 048 bins | the server's decimation stages | narrow IQ in VFO+FFT mode |
| OpenWebRX+ ≥ 1.2.129 | the profile's shared FFT | one fixed span | 48 kS/s `iq` window |

Open issues for these paths are in
[threading-review.md](../todo/threading-review.md) §5.
