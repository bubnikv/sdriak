# SDRIAK consolidated handoff

- **Workspace** — `D:/src/SDRPlusPlus`
- **Review range** — `b59ba541036800157d990b403a7083557de1e528..d9273405`
- **Live validation** — `c64c8ca2`, including Web-888 and PhantomSDR-Plus directories
- **Evidence** — `D:/src/SDRPlusPlus/build-msvc-x64-bench/receiver-validation/`

Check the current checkout before editing. Preserve local changes, including
the updated probes under `scripts/probes/`. File references identify the
reviewed code and may have moved.

## P1 — Fix first

### 1. Give playback and reconnects a single lifecycle owner

UberSDR changes IQ width by joining the old receive worker while holding
its lifecycle mutex. The worker's intentional disconnect callback stops
playback and re-enters `client.stop()`, which needs the same mutex.

Network callbacks and rigctl can also mutate playback and source selection
alongside the UI. Route lifecycle requests to one owner, associate them
with the session that produced them, and keep joins outside locks the
exiting worker can acquire. An intentional close or a late callback must
leave the replacement session intact.

Verify width changes, manual Stop, concurrent peer close, and switching
sources with an old callback pending.
[UberSDR client](../../../source_modules/ubersdr_source/src/ubersdr_client.cpp),
[main window](../../../core/src/gui/main_window.cpp)

### 2. Quiesce the local FFT writer before switching waterfall geometry

Unbinding the splitter leaves a local FFT potentially in flight. The UI
can resize the destination to a smaller server row before that FFT writes
its old length. On fallback, restore local geometry before feeding the
local writer again.

Verify activation, fallback, and rapid source changes under ASan with a
large local FFT and a much smaller server row.
[IQ front end](../../../core/src/signal_path/iq_frontend.cpp)

### 3. Redact credentials in WebSocket diagnostics

UberSDR puts passwords in the IQ and spectrum URL queries. Log and error
paths currently print full URLs. Redact initial, effective, and redirect
URLs while retaining enough information to diagnose the failing endpoint.
Verify with a distinctive test password and inspect the captured logs.
[WebSocket transport](../../../core/src/utils/proto/websock.cpp)

## P2 — Transport, compatibility, and timing

### 4. Fix KiwiSDR HTTPS and propagate terminal startup errors

Preserve the selected scheme through browser Test, Connect, `/VER`, SND,
and W/F. Keep existing host:port settings and legitimate redirects working.
An HTTPS `/VER` request succeeded on a receiver that SDRIAK subsequently
tried over plain WebSocket. Both HTTPS cases logged HTTP 0 as connected
before send failed. Require HTTP 101 for a successful WebSocket upgrade.

OpenWebRX+ and UberSDR upgrade failures can leave Play active because
`onError` updates status without retiring the session. Return playback to
idle and retain the reason. Test missing response headers, redirects,
TLS-only receivers, refusal, and terminal startup failure on loopback.
[WebSocket transport](../../../core/src/utils/proto/websock.cpp),
[KiwiSDR client](../../../core/src/utils/proto/kiwisdr.cpp),
[KiwiSDR browser probe](../../../source_modules/kiwisdr_source/src/kiwisdr_probe.cpp)

### 5. Separate directory eligibility, admission, and actual stream capability

UberSDR Test hardcodes `iq48`. Select an advertised mode. Admission alone does
not establish compatibility. A public v0.1.61 instance admitted the session
without producing frames SDRIAK could decode. Recognize the unsupported
wire format or version rejection and surface it promptly. The vendored v4
decoder matches pinned upstream apart from its attribution header.

Receiverbook version metadata is a hint. A v1.3.0-dev receiver omitted IQ
from its live mode list. Honor that list and require decoded IQ before
claiming IQ-stream success. A PhantomSDR-Plus bridge can serve waterfall
without IQ. Cover that case and its constant zoom-0 headers in regressions.

SpyServer `DEVICE_INFO` establishes protocol reachability. Label Test
accordingly if it stops there. Check the `RTL0` magic in the RTL-TCP
greeting. Use the same proxy route for SDRIAK Server Test and Connect.
[UberSDR source](../../../source_modules/ubersdr_source/src/main.cpp),
[OpenWebRX+ source](../../../source_modules/openwebrx_source/src/main.cpp),
[TCP probe](../../../core/src/gui/remote/tcp_probe.cpp)

### 6. Correct waterfall placement, resolution, and fallback

KiwiSDR, SpyServer, and UberSDR add the tuning offset when mapping
native bins back to display frequencies. Subtract it on that path.
Verify a known carrier with a nonzero offset and both IQ orientations.

UberSDR sent 1,024 and 2,048 bins. Use negotiated bin counts for zoom
requests and confirmed geometry for display, including count changes
during zoom. OpenWebRX+ sent 16,384 bins against an 8,192-bin display
cap. If keeping the cap, reduce rows in a way that preserves peaks.

SpyServer re-registers a timed-out provider on the next tick and resets
its grace period. Keep the local waterfall active until recovery or a
new session.
[KiwiSDR source](../../../source_modules/kiwisdr_source/src/main.cpp),
[SpyServer source](../../../source_modules/spyserver_source/src/main.cpp),
[UberSDR source](../../../source_modules/ubersdr_source/src/main.cpp),
[OpenWebRX+ source](../../../source_modules/openwebrx_source/src/main.cpp)

### 7. Move network waits off the render thread

Tune and view sends run synchronously in UI ticks. WebSocket sends can
wait five seconds while holding the libcurl handle mutex. SpyServer
control sends also block. Queue and coalesce commands on the connection
worker while preserving protocol order.

UberSDR VFO movement, deletion, and fallback can join secondary workers
during a frame. Detach their DSP routes on the owner thread and finish
network teardown asynchronously. Verify frame progress with delayed
writes and multiple secondary closes.
[WebSocket transport](../../../core/src/utils/proto/websock.cpp),
[UberSDR source](../../../source_modules/ubersdr_source/src/main.cpp)

### 8. Bound waterfall queue latency and per-frame work

A 16-row queue can evict every delayed row before presentation. At
20 rows/s with a one-second delay, eviction happens after about 800 ms.
Size the queue for the supported delay or reduce the accepted row rate.

The UI drains every due row and shifts the complete framebuffer for
each one. A 16-row catch-up at 1920 by 600 shifts about 70 MiB. Bound the
work per frame and batch shifts or use circular pixel storage.
[Spectrum queue](../../../core/src/signal_path/spectrum_frame.h),
[main window](../../../core/src/gui/main_window.cpp),
[waterfall widget](../../../core/src/gui/widgets/waterfall.cpp)

### 9. Right-size IQ buffers and make timing changes session-safe

The three module changes add about 122 MiB of desktop stream capacity
at load. Each UberSDR secondary adds about 45.8 MiB before its jitter
ring and decoder. Size streams from bounded producer blocks and split
larger inputs. Remove the extra forwarding copy and worker where the
prebuffer can publish directly. SpyServer pays for forwarding in bypass.

Clear pending retune markers and discard unread input with both link
workers stopped. Establish the new sample-index base before starting
them. Update the UberSDR Buffer setting coherently across active streams
or defer it to the next session. A 150-to-1000 ms change can currently
leave existing secondaries about 850 ms ahead of the primary.
[Prebuffer](../../../core/src/dsp/buffer/prebuffer.h),
[DSP stream](../../../core/src/dsp/stream.h),
[UberSDR source](../../../source_modules/ubersdr_source/src/main.cpp)

### 10. Make source selection safe in both desktop and server mode

A second SpyServer or SDRIAK Server selection can save a new address
while an old connection attempt remains pending. Replace that attempt
or reject the new selection before changing settings.

OpenWebRX+ and UberSDR register under `--server` but call ImGui directly
in their source menus. OpenWebRX+ also starts IQ from the desktop tick.
Supply a usable headless path or exclude these sources from server mode.
[SpyServer source](../../../source_modules/spyserver_source/src/main.cpp),
[SDRIAK Server source](../../../source_modules/sdriak_server_source/src/main.cpp),
[OpenWebRX+ source](../../../source_modules/openwebrx_source/src/main.cpp),
[UberSDR source](../../../source_modules/ubersdr_source/src/main.cpp)

## P3 — Hot-path cleanup and counters

### 11. Cache browser filtering and remove fractional-millisecond polling

The open browser scans every entry each frame, locks the registry per
candidate with Connectable-only enabled, and rebuilds search text. Cache
by input changes and use one registry snapshot per recomputation.

The prebuffer truncates the remaining wait to milliseconds and spins
on zero-time reads. In one Windows A/B probe at 48 kS/s and a 150 ms
target, rounding up reduced worker CPU from 109.4 to 31.2 ms over
4.99 seconds with the same 287,520 samples delivered.
[Receiver browser](../../../core/src/gui/remote/browser.cpp),
[prebuffer](../../../core/src/dsp/buffer/prebuffer.h)

### 12. Keep the KiwiSDR loss counter anchored to the last forward sequence

An older packet skips the gap increment but still rewinds the baseline.
The sequence 100, 98, 101 therefore counts two missing packets. Test
older packets, duplicates, real gaps, and wraparound.
[KiwiSDR client](../../../core/src/utils/proto/kiwisdr.cpp)

## Verification baseline

| Source | Steady-state source workers | Default source prebuffer target |
|---|---:|---:|
| KiwiSDR | 4 | 250 ms |
| SpyServer | 2 | Bypass |
| OpenWebRX+ | 3 | 150 ms |
| UberSDR | 4 plus 3 per buffered secondary | 150 ms per stream |

Six public directories fetched and parsed. Both IQ and waterfall arrived on
1 of 4 KiwiSDR, 1 of 3 Web-888, 2 of 6 SpyServer, 3 of 4 UberSDR, 2 of 5
OpenWebRX+, and 2 of 3 PhantomSDR-Plus receivers. The remaining outcomes
included refusal, occupancy, timeouts, and the compatibility cases above.

All 10 focused Windows tests and the revised Python probe checks passed.
Rebuild the four modules and rerun the focused suite after changes. Stage
DLLs beside the test executables. Use loopback for wrong replies, stalled
sends, and lifecycle races. Use ASan for FFT handoff. Desktop frame times,
sustained streaming, and multi-VFO behavior still need measurement.

Keep public rechecks short and sequential. Check capacity, pause 15 seconds
between receivers, close after the first useful frames, and leave shared
profiles alone. Use local or operator-approved receivers for load testing.
