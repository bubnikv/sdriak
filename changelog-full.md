# Complete changelog

The detailed per-release history of the SDRIAK fork, including alpha and beta pre-releases. For a brief summary of the major releases only, see [changelog.md](changelog.md).

## v1.4.1-alpha - 2026-12-15

This alpha is mostly about network receivers. It adds UberSDR and OpenWebRX+ sources and one browser for the public receiver directories. KiwiSDR, SpyServer, UberSDR and OpenWebRX+ can now show the server's own wide waterfall while streaming a narrow IQ window. Receivers behind TLS and behind a proxy are now reachable, and every network source connects, starts and stops through a reworked session lifecycle. The alpha also adds a DAB/DAB+ decoder and a native MiriSDR source, and updates Dear ImGui from 1.87 to 1.91.9b.

Much of this release is not visible directly: the DSP chain sizes its buffers differently, several threaded blocks were removed, and worker threads now hand their results to the UI through one queue. These changes touch every source, demodulator and decoder. Please report crashes, aborts with `dsp::stream overflow` in the log, audio dropouts, and Play buttons that stay in "Starting..." (see [Under the hood](#under-the-hood-changes-worth-testing)).

### Upgrade notes

- The SDRIAK Server wire protocol is now 2.0. Clients and servers must be upgraded together.
- Modules now carry an ABI tag, and the loader refuses modules built without it. Install the application, the core library and the bundled modules together, and rebuild third-party modules against this release's headers (see [For module developers](#for-module-developers)).
- The new UberSDR, OpenWebRX+ and MiriSDR sources and the DAB decoder are added, enabled, to existing configurations by a one-time migration to core config version 2. A module that already has an instance is left as it is.
- Waterfall levels are now stored per source under `waterfallLevels`. The previous global min/max values seed the local FFT's levels once.
- An RTL-TCP server that does not send the `RTL0` greeting now fails Play. Press **Retry as Raw IQ**, which is remembered per host:port.
- The proxy password of the new Network menu is stored in plain text in `config.json`.
- Android now requires Android 7.0 (API 24), as Play Console's automatic protection requires it. Android 6 devices stay on their installed version.

### Added

#### Network receivers

- **Server-side waterfall**: a network source whose server computes the spectrum (KiwiSDR W/F, SpyServer FFT, UberSDR user spectrum, OpenWebRX+ profile FFT) can show it instead of an FFT of the narrow IQ. The waterfall then spans the server's view and zooms along the server's zoom steps. The IQ covers a window of that span which follows the VFOs. Retunes take effect at the stream position where the server applies them, muting the few milliseconds around the switch. If the server stops sending spectrum, the waterfall falls back to the local FFT. The approach comes from [@jprincl](https://github.com/jprincl)'s `spyserver_vfo_source` in [SDRPlusPlus-jp](https://github.com/jprincl/SDRPlusPlus-jp), the only SDR++-family source we found that streamed the server's waterfall next to a narrow IQ stream. Its session order, span and decimation rules and gain servo carried over to the SpyServer mode below, and the same design was then extended to KiwiSDR, UberSDR and OpenWebRX+.
- **UberSDR source** for [UberSDR](https://github.com/madpsy/ka9q_ubersdr) receivers over their native API. It streams 48–384 kHz IQ as the receiver admits, uses the server's spectrum as the waterfall with zoom and pan, and gives a VFO outside the main IQ window its own 12 kHz stream while the receiver has VFOs to spare. If the link cannot sustain the chosen rate, the source offers a narrower one. The pcm-zstd stream decoder `pcm_v4.hpp` is vendored verbatim from madpsy's ka9q_ubersdr (GPL-3.0, commit 29093cde).
- **OpenWebRX+ source** for OpenWebRX+ 1.2.129 and later, the versions with an IQ mode. It decodes ADPCM and int16 IQ, uses the profile's FFT as the waterfall, and switches profiles. Each profile change is confirmed with the number of listeners it affects, and changes are limited to one per 15 s to stay clear of the server's ban threshold. A full or banning server's reason is shown. The protocol was learned from luarvique's [OpenWebRX+](https://github.com/luarvique/openwebrx) sources (AGPL-3.0) and from live sessions; no code is copied, and the ADPCM decoders are written from the IMA algorithm.
- **SpyServer VFO+FFT mode**: the server's FFT as the waterfall with a narrow IQ window inside it, and a digital-gain servo towards a -6 dBFS IQ peak, after jprincl's design. It is built on our own SpyServer client, and measurements corrected the sign of jp's FFT dB offset.
- **KiwiSDR server waterfall** over W/F with the server's zoom levels, and a 12 kHz IQ window over the VFOs. Protocol facts come from John Seamons' [KiwiSDR](https://github.com/jks-prv/Beagle_SDR_GPS) server and kiwiclient, and from live measurements.
- **Remote receiver browser**: one map and list for the receivers of the kiwisdr.com list (as served by rx.linkfanel.net), instances.ubersdr.org, the airspy.com SpyServer directory, [Receiverbook](https://www.receiverbook.de) (OpenWebRX+ and KiwiSDR), rx-888.com (Web-888) and sdr-list.xyz (PhantomSDR+ receivers through their KiwiSDR bridge). It keeps recent and favourite receivers, tests a receiver before connecting, and filters by kind, current frequency, free slots, IQ and waterfall support, and distance from a Maidenhead locator. Directories are fetched only while the browser is open and cached for 15 minutes. It replaces the KiwiSDR map selector from [SDR++Brown](https://github.com/sannysanoff/SDRPlusPlusBrown) and keeps its map, with [@qrp73](https://github.com/qrp73)'s map rendering.
- **Proxy support** in a new Network menu: no proxy, the system proxy, or a manual proxy with credentials and exclusions. The system proxy covers the Windows Internet Settings including PAC scripts and WPAD, the Android system proxy, and the usual proxy environment variables. The setting applies to all HTTP and WebSocket traffic. SpyServer and SDRIAK Server have a **Through the proxy** option that tunnels their TCP connection with CONNECT. The Windows Internet Settings reader and proxy-list parsing are adapted from [@lzh173](https://github.com/lzh173)'s [sdriak-zh](https://github.com/lzh173/sdriak-zh).

#### Decoders and hardware

- **DAB/DAB+ decoder** (Mode I) on William Yang's ([@williamyang98](https://github.com/williamyang98)) [DAB-Radio](https://github.com/williamyang98/DAB-Radio) and [ViterbiDecoderCpp](https://github.com/williamyang98/ViterbiDecoderCpp), with MP2 audio through mpg123 and HE-AAC audio through FAAD2. Its features:
  - the service chosen on each ensemble is remembered;
  - dynamic labels and the MOT slideshow;
  - a signal panel showing sync, frequency offset, bit rate, protection, error counters, codec and DAB time;
  - the playing service follows ensemble reconfigurations;
  - Viterbi decoding picks a scalar, SSE4.1 or AVX2 kernel at run time, and service decoding runs on its own thread.

  The dependency pins and the silence-recovery approach come from SDR++Brown's `dabplus_decoder` (module author Alexander Bitney, integrated by [@sannysanoff](https://github.com/sannysanoff)). William Yang and Sanny Sanoff are co-authors of the integration commit. The module replaces Alexandre Rouma's unfinished experimental DAB front end. Changes to DAB-Radio are kept as patches in `decoder_modules/dab_decoder/patches/`.
- **MiriSDR source**: a direct-USB source for Mirics MSi2500/MSi001-based receivers and SDRplay RSPs on [libmirisdr-6](https://github.com/BertoldVdb/libmirisdr-6) by Bertold Van den Bergh. It includes his `msi2500-pps` firmware and works on Android. The source has SDRplay-style controls. While streaming, it offers only the gain stages and steps the current band has, and shows which rates each IF produces and what they cost in CPU and resolution. The module is derived from the `mirisdr_source` of [@cropinghigh](https://github.com/cropinghigh) and Erik Bročko ([@ericek111](https://github.com/ericek111), OM2LT) in ericek111's SDR++ fork, and reads the receiver settings that module saved. Receiver settings and IF selection follow libmirisdr-6's SoapySDR driver.
- SDRplay: the gain in force under IF AGC and power overload events are shown. Overloads are now acknowledged, as SoapySDRPlay3, gr-sdrplay3 and SDRangel do, so that later overload events still arrive.

### User interface

- The source selector is grouped into **Local** (USB and PCIe hardware, OS audio devices, LAN hardware such as Hermes and RFspace, SoapySDR, files) and **Network** (server programs reached by host:port). Clients of a headless server see the same order without the headers. Picking the selected source again no longer restarts it, and switching sources stops playback. A saved source that is missing falls back to the first Local source.
- While a source starts, the Play button stays a Stop button, and "Starting..." or the failure reason is shown in a small overlay below the top bar, so the waterfall no longer resizes on Play. A failure message clears after 6 s.
- New **Network** menu (collapsed in existing menu orders) with the proxy settings and the proxy in effect.
- The remote receiver browser opens from the Source menu for all receiver kinds, and from each network source's **Browse...** filtered to that kind. The WebSDR view keeps its own browser with **Add**.
- With a server-side waterfall, VFOs outside the IQ window are hatched and muted, the zoom follows the server's zoom steps, and the Source menu says when the waterfall falls back to the local FFT. The recorder, IQ exporter and scanner show a notice while the IQ is narrower than the waterfall.
- The waterfall texture is sampled with linear filtering, so stretched rows look smooth instead of blocky. After a zoom, pan, level change or resize, the older rows are redrawn over the next few frames instead of all at once. With **Full Waterfall Update** off, old rows are stretched across the pane, as in 1.4.0-rc.
- Spectran HTTP has no Connect button: Play connects and Stop disconnects. Host and port are editable only while stopped, and a status line shows the playback stage or the last error.
- SpyServer: Play connects by itself, and Stop keeps the connection. SpyServer and RFspace **Connect** waits until edited Host and Port fields are applied, including the field being edited.
- RTL-TCP: **Retry as Raw IQ** for servers without the `RTL0` greeting. RTL-TCP and MiriSDR startup fields apply when they lose focus or on Play.
- SDRIAK Server remote menus:
  - edits made while the server is answering are queued and sent in order;
  - "Remote menu busy" appears only when the 16-entry queue is full, and an edit to a control the server no longer shows is dropped with the control named;
  - a slow server shows "Server not responding" instead of disconnecting;
  - a rejected startup value is reported beside its field;
  - an edit to a control the server shows disabled reverts to the server's value.
- New status lines and messages:
  - OpenWebRX+: profile changes ask for confirmation and name the listener count;
  - MiriSDR: band-dependent gain controls and rate hints;
  - SDRplay: an "In force" gain line and the power overload message;
  - Airspy HF+: open failures name their reason;
  - QMX Server: "Server not responding to tuning" and the reconnect attempt number;
  - rigctl client: the rig's `RPRT` code when it rejects a frequency read.
- File Source loads and checks a recording in the background. Play stays locked until a valid recording is loaded and says why. File and folder dialogs no longer block the UI.
- The Debug menu shows the UI dispatcher's queue depth, timings and rejected or failed tasks.
- Dear ImGui 1.91.9b: on macOS, frequency copy and paste use Cmd, as ImGui now maps Cmd to its Ctrl modifier, and waterfall gestures still use the physical Control key. Debug builds (and CI nightlies) show ImGui's duplicate-ID warnings, release builds do not. Spacing and widget details may differ slightly from 1.87.

### Changed

- **Network source lifecycle.** RTL-TCP, RFspace, SpyServer, UberSDR, OpenWebRX+, QMX Server, SDRIAK Server, Spectran HTTP and Spectran RTSA connect and tear down on a session worker, so the UI no longer waits on the network. A superseded connection is torn down before its replacement is built. Play is confirmed by the first IQ block, or fails after 10 s with the reason. QMX Server reconnects after losing a stream that delivered IQ, with a 1, 2, 4, 8, then 10 s backoff, while Play stays on. The rigctl client uses the same backoff.
- **WebSocket and HTTP on libcurl.** The WebSocket client now runs on libcurl's WebSocket API instead of its own framing over raw sockets; SDR++Brown's `WSClient` interface is kept. Receivers behind TLS (`wss://`) are reachable: 17 reachable public KiwiSDRs and 74 of 77 UberSDR instances were unreachable before. Redirects to HTTPS are followed, and KiwiSDR's `/VER` and directory fetches use libcurl and the proxy. The user agent is `SDRIAK/<version>` instead of a browser string.
- **KiwiSDR client:**
  - it follows the server's real audio rate instead of a fixed 12,000 S/s;
  - it accepts the SND packet types and sizes it used to drop;
  - it falls back to the `/kiwi/` path when the server does not answer the other one;
  - refusals (busy, IP limit, password) are reported in the server's own words;
  - KiwiSDR and KiwiSDR-compatible servers are told apart by their packets.
- **SDRIAK Server protocol 2.0:**
  - a failure of the server's upstream source ends only the current Play and keeps the connection;
  - every IQ block carries the sample rate it was produced at, so a rate change never relabels queued samples, and the client discards old-rate IQ on a rate change;
  - a superseded handshake is reported as "server busy";
  - startup fields (host, port, custom rates) are typed controls that the server validates.
- **Rigctl client:** on every connection it reads the rig's frequency and moves the panadapter to it, instead of pushing the SDR's frequency to the rig. The session runs on a worker, reconnects after an outage, and each request has a 3 s deadline.
- **Rigctl server:** `F`, `\start` and `\stop` are applied on the UI thread and answer `RPRT -9` when the UI cannot take them. Idle clients stay connected, and `\set_freq` is implemented.
- **Scanner:** the search runs on a worker. A VFO moved by hand no longer changes the scan position, and changing the selected VFO or source stops the scan. A hop that keeps the passband inside the view skips the tuning delay.
- **Spots:** the newest report per callsign is kept, and at most 128 labels are drawn, spread across the view.
- **Spectran HTTP:** connects on Play, so an idle connection no longer streams IQ at full rate (about 46 MB/s at the default rate). Play waits until the IQ is at the requested centre frequency, and a tune the receiver rejects fails Play with its HTTP error.
- **Airspy HF+:** libairspyhf updated, and the R6.0 firmware's new rate list is handled. A saved rate the firmware no longer offers falls back to 768 ksps instead of the first listed 1475 ksps. Play retries a receiver that failed to open, and a USB dropout stops playback with a message instead of freezing the waterfall.
- **Network sink:** TCP sends stay blocking, so a slow client still paces the receiver. A second client is refused at once while the first is healthy, instead of waiting silently in the backlog, and dead clients are detected with keepalive (and `TCP_USER_TIMEOUT` on Linux).
- **Decoder telemetry** (ATV, RDS, M17, radiosonde, falcon9, VOR) is published as complete records instead of written into UI state from the decoder thread. RDS holds the station's PI with hysteresis and clears the previous station's text when it changes. Radiosonde GPX and CSV logs are written on an ordered worker.
- **Android:** a rigctl `\start` while the app is in the background now starts playback in the background; the next pause stops it. Network and rigctl state advance while the app has no window.
- **Logging** uses {fmt}. Format strings are checked at compile time, `{:.2f}`-style specifiers work, floats passed as `{}` print in their shortest form (`1.5`, not `1.500000`), and a malformed format string prints raw with `[log format error: ...]` instead of throwing. Protocol text (rigctl, KiwiSDR, HTTP chunk headers), device labels and frequency labels are formatted with {fmt} too, without fixed buffers or dependence on the C locale.

### Under the hood: changes worth testing

These changes are meant to keep signal behaviour the same, but they touch code that every session runs.

- **DSP buffer sizing** (`doc/design/buffer-size-requirements-current.md`):
  - Every `dsp::stream` records its capacity. A producer that swaps more samples than the stream holds now aborts with `dsp::stream overflow: swap(n) on a stream of capacity m` in the log, instead of silently corrupting the heap. A bug that went unnoticed before now ends the application: please report such lines with the source, rate and mode.
  - A failed buffer allocation throws and is fatal by design, with the requested size in the message, instead of passing NULL to `memset`.
  - On 32-bit Android (armeabi-v7a) streams hold 262,144 samples instead of 1,000,000. HackRF's 131,072-sample blocks fit twice over. SpyServer and SDRIAK Server split their blocks to the stream's capacity, and the SDRIAK wire limit stays 1,000,000 samples, so a 32-bit Android client accepts a desktop server's blocks. A source that writes larger blocks on 32-bit Android would abort.
  - Sources derive their block size from the stream's capacity. This closes heap overflows at very high sample rates in drivers that take the block size as the buffer size (UHD, SoapySDR, LimeSDR).
  - Rate-dependent buffers (RDS, CTCSS, VOR, POCSAG, the sub-waterfall) are sized from the resampler's actual plan rather than the nominal rate ratio, which can round up. `RationalResampler` keeps only the stages its plan runs, and a failed reconfiguration emits nothing instead of passing samples through.
  - The VFO's frequency translation, decimation and filtering are one fused kernel (`RxVFOKernel`). Filters keep their history when their block capacity changes and reset only when the sample rate changes.
  - The threaded `Reshaper` and `RingBuffer` blocks are removed. The constellation, symbol and scope displays (M17, Meteor, falcon9, RyFi, pager, VOR, RDS and others) are fed by passive frame taps filled inline, with one thread fewer each. Check that they still draw and update as before.
  - The PortAudio sink converts and buffers in one lock-free single-producer, single-consumer bridge that feeds the audio callback. Watch for changes in latency and underruns.
  - The counted peak of a WFM radio session is about 294 MB at the desktop buffer size, against about 663 MB in upstream SDR++. About 77 MB is expected on 32-bit Android, but that is not confirmed on a device.
  - Core and all modules share one exported FFTW planning mutex. Each module DLL used to have its own copy, so planning in the DAB decoder or the noise reducer was not serialized against core. The mutex is deliberately never destroyed, which avoids an abort at exit on libc++ and Android's bionic.
- **Threading.** One UI dispatcher (`gui::UiDispatcher`) takes short UI state changes from worker threads and runs them on the UI thread, at most 256 tasks and about 1 ms per frame. Network clients run on session workers. The scanner, spots, file pickers and decoder telemetry post their results instead of touching UI state, and the source tick also runs on passes that draw no frame (minimized window, Android in the background). Some changes now take effect one frame later. For example, UberSDR's secondary streams close one frame after Stop.
- **Waterfall renderer.** The raw FFT history is a ring of separately allocated rows, which survives width and height changes; an FFT size change discards it. Reprojection after zoom or pan is progressive (at most 16 rows and about 1 ms per frame), texture uploads are capped at 512 KiB and four calls per frame, and textures are deleted only after the last frame that drew them. Image displays are triple-buffered.
- **Sockets.** rigctl, the IQ exporter and the network sink keep each client in its own session object, so a reconnect cannot redirect replies or split a packet between two clients. `close()` only shuts a socket down and wakes blocked threads, and the descriptor is released by the owner. On Windows, `close()` also cancels pending I/O. A partial TCP write resumes at the right offset.
- **TLS on Windows.** libcurl's Schannel backend uses best-effort revocation checks, so the TLS handshake no longer fails when the revocation service is unreachable (proxies, captive portals, mobile links). A certificate known to be revoked is still rejected.
- **Dear ImGui 1.87 → 1.91.9b** replaces the vendored ImGui and its GLFW and Android backends. Three local patches are carried forward: the ARM64EC `<intrin.h>` include, 32-bit draw indices, and the Android backend's stylus and mouse handling. Input handling changed most: key modifiers, mouse-wheel ownership of the waterfall sliders, and F11.

### For module developers

- Modules must export `_SDRIAK_MODULE_ABI_`, which `SDRPP_MOD_INFO` now does. Rebuild against this release's headers.
- Dear ImGui 1.91.9b API changes:
  - `ImageButton` lost its `frame_padding` overload; `ImGui::ImageButtonPadded()` in `style.h` keeps explicit padding;
  - `ImTextureID` is an integer (`ImU64`);
  - `IMGUI_DEFINE_MATH_OPERATORS` is defined in `imconfig.h`, so do not define it yourself;
  - `SetItemUsingMouseWheel()` is replaced by `SetItemKeyOwner(ImGuiKey_MouseWheelY)`;
  - `io.KeyMods` uses `ImGuiMod_*`.
- `flog` takes {fmt} format strings, checked at compile time. {fmt} 12 is a public dependency of `sdrpp_core`. The old `__log__` and `__toString__` entry points remain.
- `SourceManager::SourceHandler` has new fields:
  - `info.sourceInterface`, defaulting to `LocalDevice`, which decides the Local or Network group; network sources should declare `NetworkClient`;
  - `uiTickHandler`, called once per pass and also without a frame, so it must not call ImGui or GL;
  - `applyStartupControl` and `runStartupAction`, for typed remote startup controls.

  `registerSource()` takes an optional `serverTick` returning `ServerUpdate`. Sources that start asynchronously call `deferPlaybackStart()`, then `confirmPlaybackStarted()` on the first IQ block or `reportPlaybackFailure()`. `sources::PlaybackRequest`, `SourceSession<Client>`, `SessionWorker`, `LatestValue` and `sources::kFirstIqTimeout` are shared helpers for this.
- Tuning: the `onRetune` panadapter subscription is replaced by `setPanadapter()`, `setPanadapterTuneHandler()` and `reportPanadapterFrequency()`. Receiver-driven sources report frequency changes with `reportCenterFrequency()`. The `txState` event is replaced by `sigpath::setTransmitActive()` and `sigpath::isTransmitting()`.
- Never write more than `stream.capacity()` samples. Derive source block sizes with `dsp::sourceBlockSize(samplerate, stream)`, and split peer-sized blocks to the capacity. `core::setInputSampleRate(rate, true)` discards IQ queued at the old rate.
- Post UI changes from worker threads with `gui::uiDispatcher().post()` instead of calling GUI or DSP setters directly.
- In server mode, SmGui widgets drawn between `BeginDisabled()` and `EndDisabled()` ignore client changes.

### Fixed

- Android startup could block in Mbed TLS entropy initialization on older kernels; Mbed TLS now uses `/dev/urandom` on Android. Fixes [#26](https://github.com/bubnikv/sdriak/issues/26), co-authored by [@lzh173](https://github.com/lzh173).
- The IQ exporter's input queue held at most 32,768 samples per DSP block. Baseband export lost about 75% of HackRF's samples, and sources sizing blocks at rate/200 lost samples above 6.55 MS/s. A partial TCP send no longer corrupts the byte stream. The listener no longer stops while the menu still shows "Listening", and stopping it no longer hangs on macOS.
- Socket close races: a descriptor could be closed, reused and then read by another thread. An orderly peer shutdown could be hidden by a stale `EWOULDBLOCK` and spin the select loop.
- Rigctl server: `stop()` no longer spins forever, clients idle for more than a second are no longer disconnected, a handler exception no longer ends the process, and a line of trailing spaces is no longer read past its end.
- Device labels written into fixed buffers could overflow: New PortAudio device names (128 bytes), LimeSDR names with serials (256 bytes) and USRP strings (1024 bytes).
- `flog` printed the first value in every field of a format such as `{:.2f}`.
- SDRplay: overload events were never acknowledged, so at most the first one was ever delivered.
- libairspyhf includes upstream's fix for a heap overflow in sample-rate discovery.
- KiwiSDR: a server that restarted its sequence counter showed about four billion lost packets.
- RTL-TCP: the saved RTL AGC and tuner AGC settings are restored at startup.
- RFspace and Spectran HTTP bound every length and header field the peer sends, so a short or oversized value disconnects or rejects the chunk instead of reading out of bounds.
- The band plan test linked the band plan sources twice and crashed with a double free. The band plan globals are now exported, so modules on Windows share core's single copy.
- Build fixes for system {fmt} 12.2, Android i686 (DAB SSE4.1 gate), GCC 9, missing headers on Linux and macOS, and 32-bit Android FLAC at API 24. A deps build as a normal user no longer fails, because libiio and libbladeRF no longer install udev rules. A patch no longer reports itself as applied in an unpacked tarball tree without changing anything.

### Libraries and vendored code

- New:
  - [{fmt}](https://github.com/fmtlib/fmt) 12.1.0 (Victor Zverovich), a core dependency;
  - [DAB-Radio](https://github.com/williamyang98/DAB-Radio) and [ViterbiDecoderCpp](https://github.com/williamyang98/ViterbiDecoderCpp) (William Yang);
  - [FAAD2](https://github.com/knik0/faad2) (code from FAAD2 is copyright Nero AG);
  - [mpg123](https://www.mpg123.de) (Michael Hipp, Thomas Orgis);
  - [libmirisdr-6](https://github.com/BertoldVdb/libmirisdr-6) and its `msi2500-pps` firmware (Bertold Van den Bergh), replacing ericek111's libmirisdr-5;
  - UberSDR's `pcm_v4.hpp` (madpsy, GPL-3.0).
- Updated:
  - [Dear ImGui](https://github.com/ocornut/imgui) 1.87 → 1.91.9b (Omar Cornut);
  - libairspyhf to eebf116 (Airspy).
- Now used:
  - libcurl's WebSocket API;
  - zlib in core, to decompress UberSDR's gzip control replies;
  - WinHTTP, for PAC scripts and WPAD on Windows.
- Linux distribution builds now also build spdlog 1.15.0 for librfnm, because the distribution's spdlog clashes with {fmt} 12.

## v1.4.0-rc - 2026-11-07

This release candidate adds RTL-SDR Blog V4L support, hardens HackRF and RTL-SDR USB handling, fixes an Android crash in libcurl, and completes the attribution and license notices of the project.

### Added

- RTL-SDR Blog V4L support, including on Android, through osmocom librtlsdr v2.0.3. Based on the Android V4L integration by [@mrgadotti](https://github.com/mrgadotti) (Marcelo Gadotti) ([upstream #1813](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1813)).
- Every package now contains the GPL text and the notices of the bundled third-party software, in the `licenses` folder of the resources directory. `scripts/generate_third_party_notices.py` regenerates the notices.
- The About dialog shows the copyright, the no-warranty statement and where to find the licenses, it also lists all contributors and the libraries the application builds or vendors.

### Changed

- librtlsdr moved from the stalled AlexandreRouma fork to osmocom v2.0.3, bringing the latest V4/V4L tracking-filter fixes. The Android open-by-fd support and the asynchronous teardown fix are carried as patches.
- libhackrf upgraded to upstream 2026.01.3, with Android open-by-fd support carried as a patch.
- curl upgraded to 8.22.0. On macOS the bundled curl now uses Mbed TLS 3.6.7, because curl removed the Secure Transport backend. Fixes an Android abort during spots HTTP polling.
- Restored the attribution of code adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73 and from SDR++Brown by @sannysanoff: the GPL notices in the source files, the authors of the recorder, KiwiSDR and file source modules, and comments in the adapted code ([#24](https://github.com/bubnikv/sdriak/issues/24)).

### Fixed

- HackRF USB teardown is bounded and keeps objects still owned by libusb, probing and setup failures are validated, and Android no longer attempts USB device discovery. The HackRF source reports control failures and stops after a failed mandatory setup step. This targets the Android HackRF crashes reported upstream ([#1313](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1313), [#1654](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1654)), but is not confirmed to fix them.
- RTL-SDR streaming stops delivering and resubmitting transfers after cancellation, including cancellation requested from the sample callback, and runs a final cancellation sweep before the bounded drain.

## v1.4.0-beta2 - 2026-09-08

This follow-up beta completes the product rename from SDR++ iak to SDRIAK, makes QMX VFO synchronization behave like a centered panadapter, and resolves several touch-input and application-icon integration issues.

**Upgrade notes:** Desktop executable, installation and default configuration paths now use `sdriak`; settings in the previous beta's `sdrpp-iak` config directory are not migrated automatically. Android retains the existing `org.ok1iak.sdrpp` application ID and therefore upgrades in place with its app data intact. The SDRIAK Server protocol magic, fork ID and authentication salt also changed, so beta and beta2 clients and servers must be upgraded together; previously saved server passwords must be entered again.

### Added

- QMX **Sync VFO** now provides centered-panadapter behavior: the selected SDRIAK VFO is held at the QMX IF/CW offset from the IQ center and remains at the center of the waterfall independently of zoom. Frequency changes initiated by either QMX or SDRIAK update the other side without feedback loops.
- Bidirectional QMX mode synchronization. Current QMX firmware's AM mode maps to SDRIAK AM in both directions, and CW and CW-R follow the sideband implied by the QMX CW offset.
- Touch-friendly visible handles for the menu and FFT/waterfall splitters are now available whenever Touch-Friendly UI is enabled, including on touch-screen desktop systems.
- Added the Wave AM application-icon pack, with authored assets for Android launcher densities, Linux hicolor PNG/SVG installation, macOS `.icns`, Windows multi-resolution `.ico`, and in-app loading, Credits and toolbar presentation.

### Changed

- Renamed the product from **SDR++ iak** to **SDRIAK** throughout user-visible text, modules, documentation, build options, executable/library names, packages, desktop integration and CI artifacts. Legacy `sdrpp` identifiers remain only where compatibility requires them.
- Renamed the network source and module to **SDRIAK Server**, and changed the fork-specific protocol identity and authentication salt from their `sdrpp-iak` values to `sdriak` values.
- Desktop default config roots, AppImage roots, install/resource/plugin directories, executable names and package names now use `sdriak`. The macOS bundle is now `SDRIAK.app`; the Android namespace and native library names were updated while its published application ID was deliberately retained.
- Waterfall frequency-scale drag, wheel and arrow-key panning now share one tuning path. When the QMX VFO is locked to the IQ center, these interactions tune the radio while preserving the view bandwidth and VFO position.
- Android splitter recognition continues to delay a grab until the initial drag direction is known outside the visible handle, allowing vertical menu scrolling near a divider; mouse users retain an immediate precise divider target.
- The Credits dialog now uses the standard scrollbar width on every platform instead of the finger-sized bar previously drawn on Android. Its body drag-scrolls anywhere, so the wide bar only consumed content width.
- The top-bar level meter is capped at a useful draw width on large displays while remaining right-aligned.
- Expanded the fork research documentation with the M0OPK panadapter fork and updated the QMX-panadapter comparison and synchronization documentation.
- Refreshed SDRplay API download URLs. Debian 11 Bullseye `.deb` jobs were disabled after Bullseye's LTS end of life and removal of its security packages; the Ubuntu Focal AppImage retains the same glibc 2.31 baseline for Bullseye users.

### Fixed

- Selecting a different VFO on the waterfall is now a selection-only gesture: the initial mouse-down or finger-down changes selection, suppresses waterfall and overlay interaction for the remainder of that press, and cannot immediately drag or retune the VFO. Interaction resumes only after release, including when release occurs outside the waterfall. Fixes [#21](https://github.com/bubnikv/sdriak/issues/21).
- Android now reports application focus changes to ImGui, releases emulated mouse buttons and resets the touch-scroll and pinch recognizers when focus or the native window is lost. Android motion `ACTION_CANCEL` also releases tracked buttons, preventing interrupted gestures from leaving waterfall interaction latched after switching applications.
- Android Back reliably dismisses the Credits modal, and the dialog's popup lifecycle resets correctly whether it closes by Back, Escape or a tap.
- Completed application-icon integration across runtime window icons, task switching, executable/bundle metadata and desktop installation, including restoring window icons on BSD GLFW builds and keeping platform-only assets out of runtime resource bundles.
- Universal macOS bundle generation now removes duplicate runtime search paths before signing.

## v1.4.0-beta

This beta turns the alpha's experimental band picker and waterfall autoscale into more complete, stable features. It also adds a native macOS audio sink and spectrum-range navigation, makes network connection handling bounded and cancellable, and substantially hardens configuration persistence, server operation and fractional-scale rendering.

**Alpha testers:** delete the fork's config directory before upgrading to this beta. Pre-release numeric radio modes and frequency-memory layouts are deliberately not migrated.

### Added

- **Bands / Frequency — Spectrum page:** jump between named radio-spectrum ranges, clipped to the active source's tuning limits, while remembering the last frequency used in each range. The dialog's page selector and the Bands-page category selector now use a shared touch-friendly segmented control.
- Native macOS CoreAudio output sink, enabled by default alongside PortAudio. It uses UTF-8 device names, follows the selected device's nominal sample rate, avoids allocation in the render callback and falls back to a null drain when setup fails so the FFT keeps running. Addresses [AlexandreRouma/SDRPlusPlus#1776](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1776).
- Continuous waterfall auto-range: hold the contrast button to latch tracking, or tap for a one-shot fit. The estimator uses robust quantiles over the visible raw FFT span, excludes edges and DC, pools recent lines for one-shot fits, and applies asymmetric smoothing and a deadband in continuous mode.
- Shared cancellable asynchronous connector and timed DNS/connect infrastructure, initially used by the SDRIAK Server and SpyServer sources; all remaining blocking TCP connection paths now have finite timeouts. The original work was contributed by edudant in [PR #20](https://github.com/bubnikv/sdriak/pull/20), resolving [issue #19](https://github.com/bubnikv/sdriak/issues/19).

### Changed

- Waterfall level controls are now **Ref + Range** instead of independent Min/Max sliders. Auto-range moves Ref while preserving the chosen contrast range; its latched state is visible and persisted, and the control strip adapts to short touch displays.
- Band selection and IC-705-style three-register band stacking were stabilized around canonical band identities. Legacy plan segments are grouped by stable ID, overlap/service resolution is deterministic, repeat selection rotates all three fixed register positions, and the mapping provenance can be audited with the new developer tooling.
- The Bands / Frequency dialog now sizes itself from the viewport, varies grid columns and rows with available space, recentres after rotation/resize, keeps its readout and controls stable as messages change, and avoids nested scrolling on small landscape screens.
- Configuration access across core and all modules now uses scoped read/edit transactions. Unchanged values no longer dirty and rewrite `config.json`; malformed values fall back safely; lock lifetimes are shorter; shutdown flushes pending saves; desktop instances merge concurrent edits; and focused persistence/Windows-lock tests were added.
- Relative module/resource/config paths are resolved from the executable rather than the process working directory. Windows builds also declare UTF-8 as the active code page and initialize console output accordingly. Prompted by [AlexandreRouma/SDRPlusPlus#1265](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1265).
- Radio-mode names now come from one compile-time-checked table across the UI, demodulators, recorder and rigctl. Band-stack registers, bookmarks and the selected demodulator persist those stable names, removing enum-order dependencies from the first public beta's on-disk formats. Explicit bookmark import still accepts upstream SDR++'s numeric modes and normalizes them to names; export remains this-fork format. Rigctl capability reporting now includes CWR.
- Fractional UI scales render more crisply: fonts, waterfall/FFT geometry, toolbar icons, meter bars, menu strokes and frequency digits use consistent whole-pixel metrics. Added the 125% and 175% presets requested in [AlexandreRouma/SDRPlusPlus#1116](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1116) and [PR #1115](https://github.com/AlexandreRouma/SDRPlusPlus/pull/1115); ineffective sub-100% choices are disabled on standard-DPI displays.
- Developer documentation was reorganized into design, research, bug and to-do sections and expanded with band mapping/stacking, radio-mode, UI-thread, configuration and community-fork reviews.

### Fixed

- Android radiosonde decoder abort while handling RS41 frames: the vendored `sondedump` decoder treated an eight-byte, non-terminated serial field as a 31-byte C string copy, which Android's fortified libc rejected as a source-buffer over-read. The dependency patch now copies exactly the packed field width and retains the existing explicit terminator. Thanks to [@jprincl](https://github.com/jprincl).
- SpyServer and SDRIAK Server connections no longer leave the UI hanging during unreachable DNS/hosts; connection attempts can be cancelled, failures are reported in the source panel, failed Winsock non-blocking connects are detected correctly, and dead heartbeat-capable server links are noticed. Addresses [AlexandreRouma/SDRPlusPlus#1462](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1462).
- Socket descriptors are closed on networking error and remote-disconnect paths, preventing the rigctl server from eventually exhausting descriptors and refusing restarts. Listener shutdown and connection waiting races were fixed as well. Fixes [AlexandreRouma/SDRPlusPlus#1061](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1061).
- Rigctl/Hamlib interoperability: accept VFOA/VFOB/VFOC/current/None tokens, provide receive-only PTT replies, handle absent VFOs/demodulators safely, clear partial commands between clients and keep advertised modes consistent with accepted modes. Addresses [AlexandreRouma/SDRPlusPlus#1506](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1506) and [#1092](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1092).
- Server-mode source menus no longer dereference a missing ImGui context when drawing disabled controls (notably SDRplay RSP2 Hi-Z, SpyServer, Spectran HTTP and QMX Server). Fixes [AlexandreRouma/SDRPlusPlus#1630](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1630).
- Scanner restart/destruction no longer calls `std::terminate` after its worker exits by itself; worker state and ImGui disabled scopes are also race-safe. A concurrent radio-mode update no longer unbalances the ImGui stack. Fixes [AlexandreRouma/SDRPlusPlus#1658](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1658) and [#1437](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1437).
- Fixed the menu iterator invalidation crash when a draw handler creates a module ([AlexandreRouma/SDRPlusPlus#816](https://github.com/AlexandreRouma/SDRPlusPlus/issues/816)), and closed partially opened RtAudio streams before switching to null-drain fallback.
- DSP correctness fixes: guard SNR calculation when no out-of-band bins exist, avoid a negative shift while configuring an upsampling rational resampler, and publish the frequency translator phase increment without a data race or narrowing conversion.
- Config loading no longer deadlocks on early returns; BladeRF settings are not read after unlocking; LimeSDR's LNAW fallback compares antenna names correctly; shutdown saves retry only genuinely transient Windows replacement interference and fail promptly for read-only/structurally invalid destinations.
- A malformed user band-plan file no longer aborts startup: the file is named in the log and skipped while the remaining plans load. Unknown `def_mode` strings are also reported before falling back to the runtime convention.
- Assorted layout/build fixes: stable VFO-change reporting, valid positive band spans, Windows `min`/`max` and `ERROR` macro collisions, CMake runtime-DLL policy warnings, and stale waterfall lines/locks/buffers in auto-range processing.

## v1.4.0-alpha - 2026-07-19

A large UI-focused release. The headline is a touch-friendly interface overhaul that makes SDRIAK usable with a finger on Android (and previewable on desktop): an Android-metrics style overlay, a Material 3 dark theme, single-finger drag-scroll with fling, pill-handle window splitters, and an IC-705-style direct frequency-entry keypad with an integrated band picker. A new shared `PopupDialog` widget brings consistent keyboard and back-gesture handling to every modal in the app. Alongside these, a batch of desktop input fixes, radio/DSP touches, and crash fixes ported from and reported against upstream SDR++.

The band stacking feature inspired by ICOM radios is work in progress, not working correctly yet.

The waterfall autoscale is work in progress: Both the algorithm and user interface will change.

### Added

#### Touch-friendly UI

- Touch-friendly UI style overlay (`style::touchStyle`): an Android-like sizing layer applied as the final step of every re-style path (startup, scale change, Android re-init, theme switch), in dp units — ~48 dp row pitch, 24 dp slider grabs, touch extra padding, thin rounded scrollbars, Material-like rounded borderless frames and popups. It touches sizes only, so it composes with every theme. On by default on Android, off elsewhere, and toggleable live via a "Touch-Friendly UI" checkbox in the Display menu for desktop preview. The overlay was later toned down to at most ~25% over desktop metrics so it stays compact on desktop.
- Android Dark theme: a Material 3 dark palette for the touch UI — the baseline neutral surface ramp (`#141218` → `#36343B`), a blue tone-80 accent (`#A8C7FA`), precomputed 8%/12% state-layer blends for hovered/pressed, opaque popups and transparent borders. Instrument colors (FFT hold, waterfall background, meter histogram) are kept functional.
- Android: single-finger drag-scroll with fling for the menu and other scrollable windows. A recognizer sits ahead of the pinch recognizer in the input chain and withholds the touch-down from ImGui until the gesture is classified, so scrolling can never activate a widget under the finger: a vertical drag past 8 dp slop pans the window 1:1 (`SetScrollY`) and flings on release with hardware-timestamped velocity, a horizontal drag replays the press so sliders and the splitter keep working, a motionless ~200 ms hold replays the press (menu drag-reorder becomes press-hold-drag), and a quick tap replays press+release. Touches over the waterfall, top bar, scrollbars or vertical-slider column pass straight through with no added latency.
- Android: touch-friendly window splitters with visible pill-shaped drag handles and haptic feedback (routed through a new `backend::hapticTick()` JNI call), replacing the invisible fat hit bands that stole touches from the menu scrollbar, the frequency scale and the top of the waterfall.
- Radio: compact mode selector rendered as a wrapping toggle-button grid (a reusable `doToggleButtonGrid` widget, PowerSDR/Thetis-style button bank) instead of the 3-row `Columns(4)` radio buttons — rows auto-wrap and balance to the panel width, and display order is decoupled from `DemodID` (NFM WFM AM DSB RAW / LSB USB CW CW-R). The active mode is highlighted in the grid.

#### Bands / Frequency dialog

- **Frequency page:** an IC-705-inspired direct frequency-entry keypad. Holding any frequency digit for 0.5 s (mouse or touch, with a haptic tick on Android) opens the dialog — entry is in MHz with a single decimal point, ENT zero-fills the digits below the last entered one, CE clears, and pressing `.` first re-enters the current MHz digits for quick in-band retunes. Hardware keyboard (digits, dot, Backspace, Enter, Escape) works alongside the buttons and committed values are clamped to the tunable range. The layout is a 4×4 grid with a Backspace key in the Android PIN-pad position and a double-height ENT. A dialpad button next to the frequency display opens the same dialog, shown only when the top bar has room without squeezing the volume slider.
- **Bands page:** a category-filtered band grid in the Bands / Frequency dialog, built from the selected band plan. Legacy plan segments carrying the same stable `band_id` collapse into one canonical key while their original ranges remain available for containment and overlap resolution. Each band owns three rotating optional frequency/mode entries; the top entry is always current, so no separate pointer is persisted. Tapping the active band stores the current frequency, rotates all three fixed positions (third to top, top to second, second to third), initializes an empty new top from the just-saved current state, and recalls it. Long-pressing the active band keeps the live VFO state visible at the top without overwriting the saved entry if the list is cancelled; only an empty top is initialized, from an in-band VFO or the band's usable default. Choosing a populated row promotes it; an empty row can first capture the live VFO state when it still belongs to the band and is otherwise disabled. Opening the Band page resolves and scrolls to a matching band only inside the restored group without writing a register, while lifecycle save may follow manual tuning to another band only inside the current service. A band without memory uses the band plan's default frequency/mode, else a valid midpoint within the band's segment union with a heuristic mode convention. Page and category selections persist under `frequencyMemory`.
- Band-plan tuning defaults: `scripts/enrich_bandplans.py` merges default tuning info (default frequency, channel spacing, monitoring mode) from the KiwiSDR band database (`dist.dx_config.json`, [jks-prv/KiwiSDR](https://github.com/jks-prv/KiwiSDR), GPLv3) into the band-plan JSON files, matching by service category and frequency overlap with ITU-region preference. Only values genuinely present in the source are written; a mode that merely repeats the band-type convention is filtered out. The script edits files surgically (preserving indentation and line endings byte for byte), is idempotent, and the loader ignores unknown keys so the files stay backward compatible.

#### Waterfall

- Waterfall FFT min/max auto-range button ("A", under the Min/Max sliders): sets the low/high thresholds from the current FFT, scanning the middle 60% of the row to avoid band edges, filter roll-off and the DC/center spike, and persists the result. Ported from ericek111's fork, addressing AlexandreRouma/SDRPlusPlus#1729. Thanks to @ericek111 (Erik Brocko).
- Waterfall colormaps from AlexandreRouma/SDRPlusPlus#1694. Thanks to @konung-yaropolk.

#### Other

- SDRplay: per-device PPM frequency correction with persistence and live updates, adding `InputFloat`/`InputDouble` support to `SmGui` for the server-mode UI along the way. Addresses AlexandreRouma/SDRPlusPlus#1781. Thanks to @M0OPK.
- Frequency manager: right-click on the FFT or waterfall creates a bookmark at the frequency under the cursor, seeded with the selected VFO's bandwidth and mode. Implemented entirely in the frequency_manager module via the existing input handler. Ports the idea from upstream PR #1476 (issue #1475). Thanks to @Zaryob.
- Radio: CW pitch/offset preset value controls, with a step-and-popup value editor aligned to the other preset controls.
- Theme selector moved into the Display panel (refs AlexandreRouma/SDRPlusPlus#1008).

### Changed

- `PopupDialog` widget: a new core widget that encapsulates the two idioms every modal-ish popup in the app used to hand-roll — a lifecycle that arms `OpenPopup` exactly once per request and detects an ImGui-level close (Android back gesture, click outside) so it can't be undone by an unconditional re-open next frame, and focus-scoped, edge-triggered Enter/keypad-Enter to apply and Escape to cancel. It was rolled out across the app:
  - `GenericDialog` rebuilt on top of it, fixing all seven call sites (frequency-manager delete confirms, source-offset delete, module-manager confirm/error, server-source busy/auth, iq_exporter error), which previously could not be dismissed by back gesture / click-outside and had no keyboard support.
  - Frequency manager dialogs (bookmark add/edit, new/rename list, select-lists) ported over, gaining consistent Enter=apply / Escape=cancel and back/click-outside dismissal, with paired open flags collapsed into mode enums so "both dialogs open at once" is unrepresentable. Saving a bookmark with Enter/keypad-Enter and dismissing with Escape fixes AlexandreRouma/SDRPlusPlus#1758.
  - Source-menu add-offset dialog and the scheduler's task-edit popup adopted the same lifecycle.
- Android navigation reworked around the platform task model. One Back press now dismisses one UI layer (topmost popup/modal, then credits, then — earlier in development — the menu), unwinding nested popups per press; Back arrives through both dispatch models (`KEYCODE_BACK` on Android ≤ 15 and `OnBackInvokedCallback` on Android 16+ with targetSdk 36). In the final design Back no longer collapses the menu panel or offers to exit — the dismiss chain ends by backgrounding the app via `moveTaskToBack`, matching the Android 12+ default — and **exiting is done by holding the hamburger menu button for 0.6 s** (haptic tick, then an Exit confirmation modal that stops the SDR and finishes the task). The old "Back Button Asks to Exit" System option was removed with this change.
- Desktop widgets gained subtle rounding (frames/grabs/tabs 3 dp, popups 5 dp, scrollbar grabs become pills); windows and children stay square since they run edge-to-edge. The touch overlay's rounding is separate.
- Left-menu layout hardened against the touch style: width math in several panels (FolderSelect/FileSelect "…" row, frequency-manager list selector, sink volume slider, Spots enable column, module-manager buttons, WebSDR view) now computes from live `FramePadding`/`ItemSpacing`/`GetFrameHeight()` instead of hard-coded 1× pixel constants. Full-width action buttons (Record, Start/Stop, Apply, …) are inset via new `ImGui::ActionButton()`/`BeginActionRow()` helpers (16 dp touch / 10 dp desktop per side) so `CollapsingHeader` bars remain the only edge-to-edge elements. The menu-header enable checkbox alignment is likewise derived from style metrics.
- The `doFingerButton` 3×-font-height touch-button wrapper was removed now that the touch style overlay owns touch sizing globally; call sites use plain `ImGui::Button` and measure with `GetFrameHeight()`.
- RDS PS Name, RadioText and PTY Name now decode the RDS/EBU G0 character repertoire to UTF-8 at read time (raw storage unchanged), and the repertoire glyphs Roboto-Medium provides are baked into the ImGui atlas so non-ASCII station text renders correctly. Based on the approach in AlexandreRouma/SDRPlusPlus#1164, reworked to translate at read time rather than switching storage to `std::wstring`. Thanks to @attah.
- Debug menu (and the ImGui demo window) now compile only into development builds — any build with commits past the last `vX.Y.Z` release tag, or a Debug configuration, or a CI nightly (any GitHub Actions build that isn't a release-tag build). Release-tag artifacts ship without the menu; `IMGUI_DISABLE_DEMO_WINDOWS` reduces `imgui_demo.cpp` to stubs while keeping exported symbols.
- Module-com contract headers (`radio_interface.h`, `meteor_demodulator_interface.h`, `recorder_interface.h`) moved into `core/src`. These interface-only enum headers were reached via cross-module include paths by seven modules — a layering violation once core itself became a consumer (the band picker) — and all 11 cross-module `target_include_directories` entries are now gone: modules depend only on core at compile time.
- Android: the app now uses the SDRIAK launcher icon; the inert `proguardFiles` line was removed from the release build (R8/ProGuard never ran, so the app ships unobfuscated, as expected for an open-source project).
- CW filter defaults adjusted; the two `showHzPresetInput` int/float overloads were merged into a single `if constexpr` template; the Spots "Spot Lifetime" label now states its units (minutes).
- Internal: `SmGui` `DrawListElem` scalar payloads folded into an anonymous union (one scalar is live per element), shrinking each element with no wire-format or field-access change.

### Fixed

- Startup crash on a machine with **no audio output device**: RtAudio enumeration left the device list empty, so the audio sink indexed past its end (ACCESS_VIOLATION before the GUI appeared). `selectFirst()`/`selectById()` are now bounds-guarded and the menu shows "No audio output devices". Guarding alone would have stalled the whole DSP pipeline (the undrained sink blocks the shared IQ front-end that also feeds the FFT), so when no real device can be opened the sink now falls back to a lazily-constructed `dsp::sink::Null`, keeping the spectrum/waterfall live headless. Reported as #1754.
- Crash on window resize caused by an unsynchronized resize of the FFT buffers.
- Waterfall FFT auto-range ("A") no longer persists a bogus range when clicked with no live source: before the first frame `latestFFT` held the −1000 "hide everything" sentinel (or uninitialized memory), which saturated or blanked the display and survived restart. The buffers are now initialized to the sentinel and `getAutorangeValues()` no-ops unless a real, finite frame exists.
- Waterfall zoom (pinch on Android, Ctrl+scroll on desktop) is now anchored on the frequency under the first finger / mouse cursor instead of the view center, so the signal being tuned stays put on screen while zooming. The Android pinch recognizer keeps the cursor on the first finger (tracked by pointer id) rather than the pinch centroid.
- Scroll wheel over the side menu or other panels no longer also tunes the VFO: the waterfall's hover-area flags were only recomputed while the waterfall was hovered, so a fast mouse exit left them stuck and the main window's wheel-to-tune (and arrow-key tuning) kept firing anywhere. The flags are now cleared whenever the waterfall isn't hovered, and the stuck `digitHovered` flag of the frequency display was fixed too.
- Scroll-wheel tuning and the frequency display digits now work with precision touchpads and free-spinning wheels: fractional wheel deltas were truncated to zero and dropped; they are now accumulated and applied on whole steps.
- The Zoom/Max/Min sliders next to the waterfall now block wheel events from scrolling the panel under them (the upstream `SetItemUsingMouseWheel` call targeted a text label, making it a no-op).
- About (credits) dialog made usable on small touch screens: it previously closed on any touch, so the scrollbar shown when the dialog overflows the screen (e.g. phone landscape) could not be used. The content now scrolls by dragging anywhere in the dialog, the scrollbar is wider and can be grabbed without dismissing, and the dialog closes on a short tap or Escape.
- Desktop menu-width splitter no longer goes dead under the touch style: it gated its hit test on root-window hover, but the hit band straddles child windows whose hover boxes the touch style expands by `TouchExtraPadding`, swallowing the responsive sliver. It now accepts hover from any child of the main window (guarded by `IsAnyItemActive` so drags starting on menu widgets aren't stolen) and keeps the resize cursor for the whole drag. Window splitters also no longer jump to the grab point (this removes a small cursor-offset jump with the mouse on desktop too).
- The touch style overlay is now re-applied on a runtime theme switch (`ThemeManager::applyTheme()` resets rounding to zero, which previously dropped the overlay).
- KiwiSDR map: the selected-server info labels can no longer grow a scrollbar and let the wheel/touch drag scroll the map out of place; overflow is clipped instead, panning stays with the map's own drag handling.
- SDRplay: a no-op PPM device update (`sdrplay_api_Update_Dev_Ppm`) is now skipped when the value hasn't actually changed.
- Android: the drag-scroll recognizer's per-frame `tick()` bails out early when idle instead of calling `steady_clock::now()` every render frame; the Frequency-page keypad respects the source tuning range; and an out-of-bounds `digits[]` write when several typed characters arrived in one frame near the last digit was fixed.
- Minor: the baseband NR CPU-load widget ID stabilized; the source-offset input is hidden in the no-offset mode.

## v1.2.2 - 2026-07-14

First public release of the fork. Cumulatively summarized in [changelog.md](changelog.md); the same code as v1.2.2-beta3.

## v1.2.2-beta3 - 2026-07-14

### Added

- KiwiSDR: "Recent" servers list — the last 8 servers connected to (whether picked on the map, typed by hand or re-picked from the list itself) are remembered across sessions together with their location and served frequency band, for quick reconnection without going through the map.
- Level meter: clicking the meter toggles between a dBFS scale (0 dB at the right edge, negative to the left) and the original positive scale; tick labels and the numeric readout follow the active mode.

### Changed

- SNR readout reworked: SNR is now reported as the held peak in-band level over the out-of-VFO noise floor averaged over the same peak-hold window, so the value stays steady on keyed CW instead of sagging between dits and dashes. The separate "SNR Smoothing" display option was removed — smoothing of the readout is now intrinsic.
- Level meter layout: on narrow windows the meter now switches to sparse (every-other) tick labels and hides the numeric readout instead of overlapping labels, and it can grow wider on large windows.
- Application icons updated with SDRIAK branding, including the macOS and Windows icon variants.

### Fixed

- Fixed an out-of-bounds read in the FFT signal-level calculation (`calculateVFOSignalInfo`): with the VFO at the upper band edge the peak search read one float past the end of the FFT row and crashed the FFT thread (inherited from upstream).
- Fixed a startup crash-loop on Android caused by the SNR smoothing config keys being read without registered defaults (resolved by the removal of that option).
- USB streaming teardown was made sound across all libusb-based sources, fixing use-after-free crashes when stopping a source — most visibly the SIGSEGV in the Airspy HF+ source after a USB unplug on Android:
  - On Android, unplugging a device no longer closes the USB file descriptor under a live libusb handle; the connection is kept alive until the native side releases it, so cancelled transfers are reaped cleanly and a replug cannot be handed a stale connection.
  - The QMX Android USB backend's transfer teardown was reworked (submission/cancellation serialized, exact in-flight accounting, bounded 500 ms drain, leak-instead-of-free if the drain expires) and serves as the reference implementation.
  - The same defect class was fixed in the bundled drivers via PR-ready patches: libairspy, libairspyhf, libhydrasdr and librtlsdr all gained exact in-flight transfer accounting, resubmission gating during cancel, a verified cancellation drain, and a latch-and-leak fallback instead of freeing memory libusb still references. Also fixes rare stop-time crashes on desktop. An upstream librtlsdr hang (`rtlsdr_close()` spinning forever after an error-path exit from async reading) was fixed along the way.
- KiwiSDR map fixes: clicks can no longer select markers that aren't drawn (hidden full servers in Hide Full mode) or leak through a marker to pan the map, overlapping markers now offer a pick-one popup instead of silently choosing the topmost, the Zoom In/Out buttons zoom around the viewport centre, pinch-to-zoom works on Android, the served band is shown in MHz, and on phone-landscape layouts the Test button stays reachable in a fixed footer.

## v1.2.2-beta2 - 2026-07-11

### Breaking change
- Due to the change in network protocol (authentication, source tuning range synchronization), the SDRIAK network protocol is no longer compatible with upstream SDR++. SDRIAK therefore rejects connections from non-SDRIAK SDR++ forks.

### Added

- Dragon Labs source module, merged from upstream SDR++: CR8-1725 device discovery/selection through `libdlcr`, 12.5 MS/s input, internal/external clock selection, channel selection, and LNA/mixer/VGA gain controls.
- Radio squelch mode system from upstream SDR++: `Power`, `CTCSS (Mute)` and `CTCSS (Decode Only)` modes, a full CTCSS tone table with `Any`, received-tone diagnostics, and radio-module interface commands for squelch mode/level, CTCSS tone and high-pass control.
- Recorder filename timestamps can now be generated in either local time or UTC.
- SDRIAK server password authentication: protocol hello/fork compatibility checks, PBKDF2/HMAC challenge-response ported from SDRPlusPlusBrown by @sannysanoff, per-server saved auth keys, explicit server-busy/auth-failed dialogs, and a "Forget saved password" control.
- Shared RX prebuffer implementation for networked sources. The SDRIAK server source now exposes Disabled/50/100/250/500/1000 ms RX prebuffer choices, with Disabled acting as a true live bypass instead of a zero-length buffering path.
- Android release CI now builds a signed universal Play Store `.aab` and splits the universal APK into the published arm and x86 APK artifacts.

### Changed

- Merged the current upstream SDR++ master into this fork, preserving the fork-specific modules and dependency/build-system work while bringing in upstream radio, recorder, rigctl, Dragon Labs, RDS and CI fixes.
- Source tuning limits are now managed by `SourceManager`, are aware of the tuning offset used for up/downconverters, and are forwarded through the SDRIAK server protocol to remote clients.
- The main frequency selector is now constrained to the valid source range for Airspy (24 MHz-1.75 GHz), Airspy HF+ (0-260 MHz), RTL-SDR (100 kHz-1.75 GHz), QMX/QMX server (100 kHz-60 MHz), KiwiSDR served ranges, and remote SDRIAK server sources.
- KiwiSDR tuning limits now follow the selected directory entry's served band and refine to the exact server-reported `freq_offset + bandwidth` range while connected.
- WFM RDS can now disable incremental PS/radio-text updates, showing only complete updated strings when that option is off.
- `SmGui` gained separator and formatted-text helpers with bounded buffers.
- Linux CI now includes Ubuntu Resolute builds.

### Fixed

- SDRIAK server client/session handling was hardened: per-session buffers prevent displaced clients from corrupting a new connection, handshakes must complete before a client can take over the live slot, heartbeats reclaim orphaned sessions, failed authentication is rejected immediately, and malformed packets, command payloads and decompressed baseband sizes are validated before use.
- SDRIAK server remote state synchronization now applies pushed sample-rate and tuning-limit changes on the GUI thread and re-applies them when reselecting the source.
- SDRIAK server and KiwiSDR live prebuffer switching now cleanly swaps between buffered and live paths without leaving stale buffering state behind.
- Rigctl server `get_mode` responses now include the selected VFO bandwidth when available.
- WFM RDS continuation/stale-text handling fixes from upstream were merged.
- HydraSDR source/build compatibility fixes for newer `libhydrasdr` and Windows builds were merged from upstream.

## v1.2.2-beta1 - 2026-07-07

### Added

- Manual/auto AGC switch for the SSB (USB/LSB/DSB), CW/CW-R and AM demodulators, adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73: an AGC checkbox with a gain slider in dB (for AM an Off/Carrier/Audio AGC mode selector). In auto mode the slider shows the live AGC gain; in manual mode it sets a fixed gain, with the last AGC gain carried over so the audio level doesn't jump. Manual gain is still clipped to the maximum output amplitude to protect ears and speakers.
- PlutoSDR improvements adopted from the [SDRPlusPlus](https://github.com/F5OEO/SDRPlusPlus) fork by @F5OEO (Evariste Courjaud): RX1/RX2 RF input selection for hardware with a second RX input (Pluto+, ANTSDR, LibreSDR RevC), and buffer underflow / ADC overload status indicators in the source menu. A config persistence bug in the original RF input selection was fixed during the port; the CS8 streaming mode (Tezuka firmware only) and the removal of the FIR-based low sample rates were deliberately not adopted.

- FFT windows extended from 3 to 7, adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73: Rectangular, Hamming, Hann, Blackman, Nuttall, Blackman-Harris 4-term (−92 dB sidelobes) and Blackman-Harris 7-term (−180 dB sidelobes, for spur hunting next to strong carriers).

- Recorder: FLAC container and 24-bit PCM sample type, adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73. FLAC compresses baseband IQ losslessly to roughly half the size (integer sample types only; sample rates up to 1.048 MHz — a libFLAC format limit — with higher rates failing cleanly at record start). Recording uses libFLAC 1.5.0, statically bundled on Windows/Android/macOS/AppImage and the distro package on Linux .deb builds. The MP3 (LAME) recording option from the same fork was not adopted.
- Recorder: Opus lossy audio recording (`.opus`, Ogg-Opus container), in the spirit of the MP3 option from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73 but using the royalty-free Opus codec instead of MP3. Available for demodulated audio at 8/12/16/24/48 kHz (Opus's native rates), with a bitrate slider (16–256 kbps, default 128). Uses libopus 1.5.2 + libogg 1.3.6, statically bundled on Windows/Android/macOS/AppImage and distro packages on Linux .deb builds.
- File source: playback of finalized FLAC recordings, the read counterpart to the recorder's FLAC container. `.flac` files are streamed through libFLAC's decoder and presented to the rest of the module exactly as an equivalent PCM WAV would be (8/16/24/32-bit, mono/multi-channel), so all existing handling — frequency-from-filename parsing, looping, the format/duration readout — applies unchanged. The reader is picked from the file's magic bytes, not its extension, and the file dialog now lists `*.wav` and `*.flac`. The FLAC decoder lives in core next to the recorder's encoder (libFLAC stays a private core dependency). Unlike the WAV reader, an unfinalized FLAC left by a crashed recorder (no total sample count in its header) is not recovered — a compressed stream's length can't be derived from the file size — and is reported as unplayable rather than mis-timed.

### Changed

- FFT amplitude calibration (also from @qrp73): the FFT window is now normalized to unity coherent gain, so a sinusoid reads its true dBFS amplitude with any window, any FFT size/rate combination, and any zero padding. Previously the reading was only correct for the rectangular window, and the displayed level also sagged when the FFT rate was raised. **With the default Nuttall window all FFT/waterfall levels now read ~9 dB higher (Blackman: ~7.5 dB), so saved waterfall min/max ranges will need a one-time re-adjustment.** The noise floor still shifts slightly between windows (equivalent noise bandwidth) — that is physically correct and matches bench spectrum analyzers.
- The SNR meter in the top bar was replaced by a signal level meter, adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73: a level bar in dBFS (peak FFT level within the VFO bandwidth) with a peak hold marker over the last 10 FFT frames, plus a numeric readout of the peak level and the SNR.
- File source WAV support extended, adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73: plays RF64 (>4 GB recordings), WAVE_FORMAT_EXTENSIBLE, 8/16/24/32-bit PCM and 32/64-bit float, mono and multi-channel files, and recovers unfinalized recordings from crashed recorders. The sample format is auto-detected (the "Float32 Mode" checkbox is gone), the menu shows the detected format and duration, filename frequencies are also parsed with kHz/MHz/GHz units and decimals (HDSDR/SDR Console naming), and selecting a file during playback — previously a crash — is now disabled.
- Squelch improvements adopted from the [SDRPP](https://github.com/qrp73/SDRPP) fork by @qrp73: 1 dB hysteresis when closing and a 100 ms above-threshold hold before unmuting, so the squelch no longer chatters at the threshold or pops open on short noise spikes. The hold is sample-count based in this port, exact at any IF sample rate.
- PlutoSDR (also from @F5OEO): larger IIO buffers (50 ms, 8 kernel buffers) to avoid underflows at high sample rates over USB and network, device scan now covers both the USB and network backends, extended device whitelist (Pluto+, ad9361, FISH), and the full libiio description is shown as the device name.

### Fixed

- Squelch level dB math (also from @qrp73): the threshold now uses `20*log10` of the mean signal amplitude instead of `10*log10`, so the slider value is in real dB. Previously saved squelch levels will trigger differently and need re-adjusting.

## v1.2.2-beta - 2026-07-06

### Added

- Frequency manager: merged the improvements from [`bookmark_manager`](https://github.com/darauble/bookmark_manager) by @darauble (Darau Ble), with contributions by @daviderud (Davide Rovelli), directly into the stock frequency manager module (the config format stays backward compatible): waterfall labels arranged in up to 10 rows with overlap avoidance, per-list colors, text-only and flag-style label options, UTC start/end times and week days per bookmark with off-air greying (UTC helpers from `shortwave-station-list-sdrpp` by Otto Pattemore), notes and geo info fields, a sortable bookmark table, click-to-select of waterfall labels, and moving bookmarks between lists. Several issues found in the original were fixed during the merge (crash on malformed list color, buffer overflows on long imported strings and malformed `days` arrays, stale label hit-testing, new bookmarks ignoring the selected target list, and a crash on malformed import files).
- IF noise reduction (LogMMSE/OMLSA) module, ported from SDRPlusPlusBrown by @sannysanoff.

### Changed

- IF noise reduction hardening and refactoring after the port: crash safety and correct attach/detach to the IF chain, TX and samplerate awareness, removal of debug scaffolding and dead code, value-semantics arrays with a trimmed API and opt-in buffer recycling, a generated `expn()` lookup table replacing the hardcoded one, and UI polish.
- Const correctness fixes of `dsp::complex_t`.
- CI: Android Debug APKs are now opt-in and the Build Android workflow can be triggered manually (`workflow_dispatch`).

### Fixed

- IF noise reduction: fixed a buffer overflow in `logmmse_all()` output with large IF bandwidths and an out-of-bounds read in the `expn()` lookup.

## v1.2.2-alpha4 - 2026-07-04

### Added

- New CMake-based dependency build system, ported from PrusaSlicer's (written by Tamas Meszaros, @tamasmeszaros): all third-party libraries are now built from source instead of pulling prebuilt binary blobs. This enables native Windows on ARM64 builds and removes the need for the custom Android SDR-kit Docker image.
- Native Windows on ARM64 builds.
- Linux AppImage builds, with isolated config root.
- Radiosonde decoder plugin, merged directly into SDRIAK from `sdrpp_radiosonde` by @dbdexter-dev (Davide Belloli), built on his `sondedump` decoding library.
- Spots module, merged from [`sdrpp-spots`](https://github.com/gerner/sdrpp-spots) by @gerner.
- WebSDR view module, based on the KiwiSDR map and waterfall code from SDRPlusPlusBrown by @sannysanoff.
- libcurl integration for HTTPS and secure WebSockets, statically bundled and exported through `sdrpp_core`.
- KiwiSDR improvements merged from the `qrp73`/`sdr73` forks by @qrp73: server selection by address and port, server band parsing, and map improvements (day/night terminator, country colors, hover tooltips, and a runtime-toggleable marker style).

### Changed

- Reworked the WebSocket client for RFC 6455 correctness and hardening (handshake validation, fragmentation, redirect handling, and concurrency/write safety).
- Networking hardening and cleanup across the KiwiSDR and web modules.

### Fixed

- QMX on Linux: fixed an exception when enumerating ALSA audio devices (#3).
- Fixed input events leaking through overlapping ImGui windows.
- Fixed `flog` string conversion for all numeric types supported by `to_string`.
- Fixed a Debian package build regression where optimization was disabled.

## v1.2.2-alpha3 - 2026-04-21

### Added

- Merged KiwiSDR support from SDRPlusPlusBrown by @sannysanoff.

### Changed

- Further steps to fork from upstream with SDRIAK branding so that SDRIAK could live side by side with upstream SDR++ on the same system. Fixed Linux Debian packages broken by the previous branding pass.
- Fix of default audio sink on Linux with ALSA audio API selected: Don't let the ALSA audio queue dry up if radio is stopped. The ALSA sink would not restart if the radio was paused and restarted.

## v1.2.2-alpha2 - 2026-04-19

### Changed

- Reworked high DPI display handling: The display DPI is newly respected.
- A new user display scaling factor now multiplies with the display native DPI scale.
- General clean-up of the UI scaling code to respect the display and user scaling factors.
- Expanded the touch region around the view splitters on Android so that they could be touched by thick fingers.

## v1.2.2-alpha1 - 2026-04-19

### Added

- Added Android audio rerouting when the preferred audio output changes.
- Added Ctrl+scroll waterfall bandwidth zooming.
- Added initial Android multi-touch support for waterfall zooming.

### Changed

- Updated CI artifact naming to include version information, commit distance, and commit hash from `git describe`.
- Added the `sdriak` name to release artifacts and Linux Debian packages to keep this fork isolated from upstream SDR++ packages.
- Reworked CI release handling to read version information from `version.h`.

### Fixed

- Fixed Android audio sink behavior by pausing and restarting audio output to work around devices that lock when the audio queue dries up.
