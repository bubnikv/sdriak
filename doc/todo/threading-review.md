# Threading and receiver lifecycle: open work

- **Date** 2026-12-15
- **Status** Open. The rules in force today are in [threading.md](../design/threading.md).
- **Method** Read from the tree. Thread counts and costs are derived from the code, not measured.

## 1. Open findings

| # | Kind | Finding | Location |
|---|---|---|---|
| 1 | UI stall | Meteor: the DSP thread holds `recMtx` during `recFile.write()`, and the UI's start/stop takes it and opens the file. Recorder: `start()`/`stop()` open and close the `wav::Writer` (headers, Opus flush) on the UI thread, and the writer's mutex is held by the DSP thread during each write. A slow disk stalls the frame. | `decoder_modules/meteor_demodulator/src/main.cpp`, `misc_modules/recorder/src/main.cpp` |
| 2 | Latent | `Event<T>` is unsynchronized (`core/src/utils/event.h`). `sigpath::txState` is emitted on the QMX CAT poller thread. It has no subscribers; every consumer reads the atomic `isTransmitting()`. Left as is by decision. | `core/src/signal_path/signal_path.cpp` |
| 3 | Misleading | Scalar DSP setters (`Volume::setVolume`, `NoiseBlanker::setLevel`/`setRate`, `PowerSquelch::setLevel`, ...) take `ctrlMtx`, but `process()` never does, so the lock synchronizes nothing. `setRate()` writes `_rate` and `_invRate`, which the worker can read half-updated. | `core/src/dsp/**` |
| 4 | Fragile | About 15 hardware source menus read `_this->running` on both sides of a disabled scope, the #1437 pattern. `running` is written only on the UI thread in GUI mode, so it cannot fire today. | e.g. `source_modules/hackrf_source/src/main.cpp` |
| 5 | Waste | WFM always starts its 2-thread RDS branch (`rdsDemod` and the RDS handler), whether RDS is on or not. | `decoder_modules/radio/src/demodulators/wfm.h` |
| 6 | Waste | The recorder runs its level meter chain (volume, splitter, meter: 3 threads) all the time, even when not recording, and the radio's stream copies every packet to it. | `misc_modules/recorder/src/main.cpp` |
| 7 | Waste | Each `SessionWorker` is a detached thread that waits forever. `SourceSession` keeps one blocked for the life of each connection. Disabled modules still own one (radiosonde's log). | `core/src/utils/session_worker.h`, `source_session.h` |
| 8 | Unverified | The DAB decoder defaults to off, but installs that ran the version-2 config migration keep it enabled; no migration turns it off. | `core/src/core.cpp` |

## 2. Receiver sessions and spectrum

Carried over from the network-source reviews of 2026-11-25 and 2026-11-26.
The design they refer to is [network-spectrum.md](../design/network-spectrum.md).

- **Session-owned spectrum.** Couple provider registration, frame
  publication, display span, IQ-window state and fallback to one source
  session, and withdraw them as a unit. Make sure no local FFT is still in
  flight when the waterfall geometry switches to a smaller server row, and
  restore local geometry before feeding the local writer again on fallback.
- **KiwiSDR fallback.** A buffered retune marker can reapply a nonzero VFO
  offset after the local FFT path cleared the window. Invalidate pending
  retune detection and queued mute/commit callbacks with a window generation.
  Audit the same in SpyServer.
- **Bin placement.** Verify a known carrier with a nonzero tuning offset and
  both IQ orientations through `placeSpectrumFrame()` for every provider.
- **Buffered IQ links.** Put the repeated stop, discard unread input, clear
  markers, set the sample-index base and restart sequence inside
  `PrebufferedLink` or one small owner. All IQ connections within one Play,
  including UberSDR secondaries opened later, use the buffer setting captured
  at Play.
- **Control queues.** Give the WebSocket, SpyServer and KiwiSDR tune/view
  queues one acceptance, batching and cancellation semantics. Keep ordered
  multi-message setup as one batch, coalesce only equivalent replaceable
  messages.
- **`ConnClass::close()`** can join a reader while holding a lock a receive
  callback needs to close the same connection. Give cancellation and joining
  one owner and join outside that lock.
- **Android.** USB tuning during resume still runs on the owner thread.
  Evaluate one shared notification for USB refresh, with discovery on a
  worker.
- **Receiver browser model.** See [remote-receiver-browser.md](remote-receiver-browser.md).
- **Not built.** Falcon9 and the weather-satellite decoder fail to build at
  the removed `dsp/pll.h` include. Falcon9 writes its camera stream to ffplay
  and `output.ts` on the DSP thread; the HRPT module does not release its
  decoder on instance removal.
- **Not verified live.** RFSpace, Spectran (HTTP and USB) and QMX Server
  against physical receivers; Radiosonde frame reception; Discord IPC; an
  intermittent IQ stall at a 262 144-point FFT over SpyServer on a 4G link.

## 3. Thread census, default desktop session

RTL-SDR, Radio in WFM, Audio sink, default modules. The DSP part matches
[dsp-pipeline.md](../design/dsp-pipeline.md) §4.1:

| Part | Now | Target | How |
|---|---|---|---|
| UI, config autosave, RTL-SDR source | 3 | 3 | Needed |
| Input ring (`SampleFrameBuffer`) and IQ splitter | 3 | 1 | Bounded SPSC ring whose one consumer also fans out |
| FFT branch (`fftSink`) | 1 | 1 | Already one thread; make it drop when it falls behind, which takes the FFT out of series with audio |
| Radio: VFO, demodulator, AF resampler, de-emphasis | 4 | 1 | One receiver thread running a list of kernels in place |
| WFM RDS branch with RDS off | 2 | 0 | Start on demand; 1 with RDS on (decode inline in `RDSDemod`) |
| Radio stream (splitter, volume) and `stereoPacker` | 3 | 1 | One stage: copy, gain, pack |
| RtAudio callback | 1 | 1 | Driver-owned |
| Recorder level meter | 3 | 0 | Peak computed in the stream stage, published atomically |
| Idle `SessionWorker`s (radiosonde log, picker validation) | 2 | 0 | Shared pool |
| **Total** | **~22** | **~8** | |

Each removed DSP hop also removes one `dsp::stream` (16 MB at the desktop
constant, 4 MB on 32-bit Android), two mutex/condition-variable pairs, one wake
per packet, and a `TempStop` restart site.

## 4. Proposals

### 4.1 One owning thread per piece of state, with typed channels

Every piece of state is changed by one thread. Others read a published
immutable copy and send changes as messages. Nobody waits. This is the
concrete first step of the broader
[ui-control-and-presentation.md](../design/ui-control-and-presentation.md).

| Direction | Channel |
|---|---|
| Any thread reads UI-owned state | `Published<T>`: the owner publishes an immutable snapshot after a change (`std::atomic_load`/`atomic_store` on `shared_ptr` in C++17); readers take a pointer without waiting |
| Any thread changes UI-owned state | Public setters of UI-owned services hand themselves over to the UI thread when called elsewhere, as `setPlayState()` does |
| UI sets a DSP parameter | `Param<T>` (lock-free atomic, or a `Published` struct for related values), read once per block. `TempStop` only for structural changes. |
| Worker or DSP to UI | `LatestValue<T>` or `UiDispatcher::post` (keep) |
| UI to worker | Serial queue on the shared pool (§4.3) |
| DSP to widget | `FrameTap` / `tryWrite` (keep) |

Supporting pieces:

- `UiLink`: a `weak_ptr` lifetime token a module holds. Posted work is
  dropped once the module is gone. Replaces per-module generation and
  `cancelled` checks.
- `UI_THREAD()`: a debug-only assertion at the entry of every UI-owned API
  (`VFOManager` and `WaterFall` setters, `tuner::tune`, `selectDemod`,
  `Event<T>::emit`/`bindHandler`). Optionally, clang thread-safety
  annotations on the Android and macOS builds.
- Encapsulate the globals: make `WaterFall::vfos`, `selectedVFO` and similar
  fields private behind UI-thread accessors plus a published view.

Cost: no new threads. No per-object mutexes; the C++17 `shared_ptr` atomics
use a small process-wide lock pool. The scalar-setter `ctrlMtx` locks go away.

Applied: `VFOManager` republishes name, absolute frequency, offset and
bandwidth after each change, which also removes the one-poll mismatch rigctl
`f` can show during a GUI retune. Radio publishes mode, bandwidth and menu
flags as one snapshot, read by rigctl, Discord and the recorder's filename.

### 4.2 Fewer DSP threads

- **Receiver thread.** Replace `dsp::chain` in a radio with one block that
  runs the VFO kernel, IF kernels, demodulator and AF kernels in place.
  Enabling a stage is a flag; no relinking, no idle streams. The pieces are
  already kernels.
- **Input ring and fan-out** in one consumer thread; a drop policy for the
  FFT thread.
- **RDS on demand**, decoded inline.
- **Sink stage**: splitter, volume, packer and the recorder's level meter in
  one block.

Parallelism inside one radio drops, but a WFM chain at 250 kS/s is a small
fraction of a core and the VFO's full-rate work dominates either way. Latency
and jitter improve.

### 4.3 Shared elastic pool for background jobs

Thread creation is cheapest on Linux and Android, somewhat more on macOS, and
most expensive on Windows (`DLL_THREAD_ATTACH` across ~50 loaded DLLs), but
tens to hundreds of microseconds is not a bottleneck at our rates. The reason
for a pool is idle threads and one consistent mechanism, not speed.

- **Use it for** short or occasional jobs: `SessionWorker`, `SourceSession`
  teardown, recorder/meteor/radiosonde/Falcon9 file I/O, config autosave, DNS
  and connects, TCP probes, path validation, the `std::async` uses.
- **Not for** DSP blocks (blocking loops), driver callbacks, network receive
  loops, DAB decoding and HRPT compositing (continuous CPU), native file
  dialogs (minutes).
- **Our own, about 150–200 lines.** Requirements no stock pool meets together:
  (a) a baseline of one thread, growing when all threads are busy for about
  50 ms with work pending, retiring after a few idle seconds, capped near 16;
  (b) per-owner serial queues with `SessionWorker`'s latest-only replacement;
  (c) shutdown that abandons pending work without waiting for the running
  job. Asio has fixed-size pools and no latest-only mode; BS::thread_pool has
  no queues or growth; Taskflow and oneTBB target compute graphs; the Windows
  pool and macOS dispatch queues fit but Linux has no equivalent.
- `SessionWorker` keeps its interface and becomes a queue on the pool.
  `SourceSession` posts teardown instead of blocking a thread.

With a baseline of one thread, the pool behaves as a single serial worker in
the normal case, which fits disk writes (one serial resource, per-file order
for free), Discord IPC, path validation and small CPU jobs. A baseband
recording at 160 MB/s needs a bounded queue with a drop policy.

### 4.4 Later, separate

- rigctl server and receiver-directory probes on one polling (`select`)
  thread instead of a thread per client or probe.
- DSP task graph instead of thread per block (see `dsp-pipeline.md` §7).

## 5. Order

Next: `UI_THREAD()` asserts, `Published<T>` for `VFOManager` and radio, the
pool with `SessionWorker` ported, findings 1, 5 and 6.
Later: receiver thread, input ring and FFT rework, `Param<T>` across DSP
setters (finding 3), §2, polling rigctl and probes.
