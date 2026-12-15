# Threading review: findings and proposals

- **Date** 2026-12-15
- **Status** Open. Builds on [ui-thread-and-receiver-follow-up.md](ui-thread-and-receiver-follow-up.md) and [ui-thread-sync.md](../bugs/ui-thread-sync.md).
- **Method** Read from the working tree. Thread counts and costs are derived from the code, not measured.

## 1. What is already in order

The 2026-12-05 threading pass converted most modules. These were checked again and need no work:

- **Scanner.** The search runs on a worker over a copied trace and posts one decision. All state changes happen in the frame tick.
- **Radiosonde, ATV, VOR, M17, RDS, Falcon9 GPS log.** Owned snapshots through `LatestValue`, a triple-buffered image, a bounded log queue.
- **DAB.** The decoding thread publishes status under a mutex. The slide image is shared by pointer.
- **Pager, RyFi, KG-SSTV, meteor diagrams.** `tryWrite()` to the diagram widgets, or log lines only.
- **Network sources** (KiwiSDR, SpyServer, UberSDR, OpenWebRX+, SDRIAK Server, RFspace, QMX Server, Spectran). GUI work runs in `uiTick`. Network threads record failures under a lock.
- **Hardware source menus.** `running` is written only by `start()`/`stop()`, on the UI thread in GUI mode.
- **File and folder pickers, Spots, WebSDR View, Discord, iq_exporter, rigctl client, QMX CAT status.** Workers post or publish, and the UI applies the result.
- **`MainWindow::setPlayState()`** hands itself over to the UI thread.
- **Callers of the radio's setters** (band stack, frequency manager, QMX sync, LogMMSE): all on the UI thread.
- **LogMMSE CPU watchdog.** The DSP thread publishes an atomic reason, and the menu acts on it.
- **rigctl writes.** `F`, `M` (mode and bandwidth), `AOS`/`LOS`, `\start`/`\stop` post to the UI dispatcher (working tree, 2026-12-15).

## 2. Open findings

| # | Severity | Finding | Location |
|---|---|---|---|
| 1 | Crash | `VFOManager::vfoExists()`, `getOffset()` and `getBandwidth()` search `vfos` without `m_vfoMtx`, while `createVFO()`/`deleteVFO()` take it. rigctl calls the getters from its network thread, so a VFO deleted at the same moment is a use-after-free. rigctl is the only caller that is not on the UI thread. | `core/src/signal_path/vfo_manager.cpp:145`, `:194`, `:215` |
| 2 | Data race | The rigctl reads `f` and `m` read the waterfall centre frequency, the VFO offset and bandwidth, and the radio's `selectedDemodID`/`selectedDemod` on the network thread. A retune can also combine a new centre with an old offset. | `misc_modules/rigctl_server/src/main.cpp` |
| 3 | Fragile | The recorder menu reads `recording` on both sides of three disabled scopes, the #1437 pattern. Since the `AOS`/`LOS` change every writer is on the UI thread, so it cannot fire today. About 15 hardware source menus read `_this->running` the same way, and are safe for the same reason. | `misc_modules/recorder/src/main.cpp:261/325`, `329/336`, `350/354` |
| 4 | Data race, display only | Counters written by DSP threads and read by menus without synchronization: meteor `dataWritten` (a `uint64_t`, can tear on 32-bit ARM), recorder `ignoringSilence` and `writer.getSamplesWritten()`, LogMMSE `percentUsage`. | meteor, recorder, `noise_reduction_logmmse` |
| 5 | UI stall | Meteor: the DSP thread holds `recMtx` during `recFile.write()`, and the UI's start/stop takes it and opens the file. Recorder: `start()`/`stop()` open and close the `wav::Writer` (headers, Opus flush) on the UI thread, and the writer's mutex is held by the DSP thread during each write. A slow disk stalls the frame. | `decoder_modules/meteor_demodulator/src/main.cpp:164-196`, `misc_modules/recorder/src/main.cpp` |
| 6 | Latent | `Event<T>` is unsynchronized (`core/src/utils/event.h`). `sigpath::txState` is emitted on the QMX CAT poller thread. It has no subscribers today; every consumer reads the atomic `isTransmitting()`. | `core/src/signal_path/signal_path.cpp:17` |
| 7 | Misleading | Scalar DSP setters (`Volume::setVolume`, `NoiseBlanker::setLevel`/`setRate`, `PowerSquelch::setLevel`, ...) take `ctrlMtx`, but `process()` never does, so the lock synchronizes nothing. `setRate()` writes `_rate` and `_invRate`, which the worker can read half-updated. | `core/src/dsp/**` |
| 8 | Waste | The DAB decoder was enabled by default, so every session ran a second receiver: a 2.048 MS/s VFO, OFDM sync, 6 threads. Default changed to off (working tree). Installs that already ran the version-2 migration keep it on. Its constructor still calls `enable()`, so a disabled instance briefly starts and stops at launch. | `core/src/core.cpp:345`, `decoder_modules/dab_decoder/src/main.cpp:249` |
| 9 | Waste | WFM always starts its 5-thread RDS branch, whether RDS is on or not. | `decoder_modules/radio/src/demodulators/wfm.h` |
| 10 | Waste | The recorder runs its level meter chain (volume, splitter, meter: 3 threads) all the time, even when not recording, and the radio's stream copies every packet to it. | `misc_modules/recorder/src/main.cpp:454` |
| 11 | Waste | Each `SessionWorker` is a detached thread that waits forever. `SourceSession` keeps one blocked for the life of each connection. Disabled modules still own one (radiosonde's log). | `core/src/utils/session_worker.h`, `source_session.h` |

### 2.1 Fixed in the working tree (2026-12-15, not built)

- **Finding 1:** the `VFOManager` getters take `m_vfoMtx`.
- **Finding 2:** `WaterFall::centerFreq` is atomic. The radio answers `GET_MODE` from an atomic `selectedDemodID` before touching `selectedDemod`. rigctl's `tuningEnabled`/`recordingEnabled` are atomic. `F` and `M` record a pending value that `f` and `m` return until the queued job has applied it (expires after 2 s; tied to the VFO). A GUI retune can still show centre and offset from different moments for one poll.
- **Finding 3:** the recorder reads `recording` once per frame. The source menus are unchanged.
- **Finding 4:** meteor `dataWritten`, recorder `ignoringSilence`, `wav::Writer::samplesWritten` and LogMMSE `percentUsage`/`disableCpuDeactivation` are atomic.
- **New, fixed:** the LogMMSE menu pushed a red text style when `percentUsage > 80` and popped it after a second read. The DSP thread updates the value every 400 ms, so a crossing between the reads unbalanced the ImGui style stack, the #1437 crash class. It now reads the value once.
- **Finding 8:** DAB defaults to off and starts in `postInit()`, so a disabled instance no longer starts and stops at launch. No migration: installs that ran the version-2 migration keep it enabled.
- **Related, from the buffer review:** `RxVFO` splits its input when its output would overrun the stream (see `buffer-size-requirements-current.md` §4.2), and Audio NR2 processes every whole block buffered instead of one per packet, which let its backlog grow without limit.

Finding 6 (`txState`) is deliberately left as is.

## 3. Thread census, default desktop session

RTL-SDR, Radio in WFM, Audio sink, default modules (DAB still on):

| Part | Now | Target | How |
|---|---|---|---|
| UI, config autosave, RTL-SDR source | 3 | 3 | Needed |
| Input ring (`SampleFrameBuffer`) and IQ splitter | 3 | 1 | Bounded SPSC ring whose one consumer also fans out |
| FFT (`Reshaper` x2, `fftSink`) | 3 | 1 | One FFT thread on a ring that drops when it falls behind; takes the FFT out of series with audio |
| Radio: VFO, demodulator, AF resampler, de-emphasis | 4 | 1 | One receiver thread running a list of kernels in place |
| WFM RDS branch with RDS off | 5 | 0 | Start on demand; constellation through `FrameTap`. 1 with RDS on. |
| Radio stream (splitter, volume) and `stereoPacker` | 3 | 1 | One stage: copy, gain, pack |
| RtAudio callback | 1 | 1 | Driver-owned |
| Recorder level meter | 3 | 0 | Peak computed in the stream stage, published atomically |
| DAB decoder | 6 | 0 | Now off by default |
| Idle `SessionWorker`s (radiosonde log, picker validation) | 2 | 0 | Shared pool |
| **Total** | **~33** | **~9** | |

Each removed DSP hop also removes one `dsp::stream` (16 MB at the desktop constant, 4 MB on 32-bit Android), two mutex/condition-variable pairs, one wake per packet, and a `TempStop` restart site.

## 4. Proposals

### 4.1 One owning thread per piece of state, with typed channels

Every piece of state is changed by one thread. Others read a published immutable copy and send changes as messages. Nobody waits.

| Direction | Channel |
|---|---|
| Any thread reads UI-owned state | `Published<T>`: the owner publishes an immutable snapshot after a change (`std::atomic_load`/`atomic_store` on `shared_ptr` in C++17); readers take a pointer without waiting |
| Any thread changes UI-owned state | Public setters of UI-owned services hand themselves over to the UI thread when called elsewhere, as `setPlayState()` does |
| UI sets a DSP parameter | `Param<T>` (lock-free atomic, or a `Published` struct for related values), read once per block. `TempStop` only for structural changes. |
| Worker or DSP to UI | `LatestValue<T>` or `UiDispatcher::post` (keep) |
| UI to worker | Serial queue on the shared pool (section 4.3) |
| DSP to widget | `FrameTap` / `tryWrite` (keep) |

Supporting pieces:

- `UiLink`: a `weak_ptr` lifetime token a module holds. Posted work is dropped once the module is gone. Replaces per-module generation and `cancelled` checks.
- `UI_THREAD()`: a debug-only assertion at the entry of every UI-owned API (`VFOManager` and `WaterFall` setters, `tuner::tune`, `selectDemod`, `Event<T>::emit`/`bindHandler`). It would have caught #1437 and finding 1 on first run. Optionally, clang thread-safety annotations on the Android and macOS builds.
- Encapsulate the globals: make `WaterFall::vfos`, `selectedVFO` and similar fields private behind UI-thread accessors plus a published view.

Cost: no new threads. No per-object mutexes; the C++17 `shared_ptr` atomics use a small process-wide lock pool. The scalar-setter `ctrlMtx` locks go away.

Applied: rigctl reads become `vfoManager.view()` plus a published radio state, and its setters are fire-and-forget. `VFOManager` republishes name, absolute frequency, offset and bandwidth after each change. Radio publishes mode, bandwidth and menu flags as one snapshot, read by rigctl, Discord and the recorder's filename. Pending-value overlay for set-then-get: rigctl records the requested mode or frequency in an atomic before replying, `m`/`f` return it until the queued job clears it.

### 4.2 Fewer DSP threads

- **Receiver thread.** Replace `dsp::chain` in a radio with one block that runs the VFO kernel, IF kernels, demodulator and AF kernels in place. Enabling a stage is a flag; no relinking, no idle streams. The pieces are already kernels.
- **Input ring and fan-out** in one consumer thread; **FFT** on one thread with a drop policy.
- **RDS on demand**, constellation via `FrameTap`.
- **Sink stage**: splitter, volume, packer and the recorder's level meter in one block.

Parallelism inside one radio drops, but a WFM chain at 250 kS/s is a small fraction of a core and the VFO's full-rate work dominates either way. Latency and jitter improve.

### 4.3 Shared elastic pool for background jobs

Thread creation is cheapest on Linux and Android, somewhat more on macOS, and most expensive on Windows (`DLL_THREAD_ATTACH` across ~50 loaded DLLs), but tens to hundreds of microseconds is not a bottleneck at our rates. The reason for a pool is idle threads and one consistent mechanism, not speed.

- **Use it for** short or occasional jobs: `SessionWorker`, `SourceSession` teardown, recorder/meteor/radiosonde/Falcon9 file I/O, config autosave, DNS and connects, TCP probes, path validation, the `std::async` uses.
- **Not for** DSP blocks (blocking loops), driver callbacks, network receive loops, DAB decoding and HRPT compositing (continuous CPU), native file dialogs (minutes).
- **Our own, about 150–200 lines.** Requirements no stock pool meets together: (a) a baseline of one thread, growing when all threads are busy for about 50 ms with work pending, retiring after a few idle seconds, capped near 16; (b) per-owner serial queues with `SessionWorker`'s latest-only replacement; (c) shutdown that abandons pending work without waiting for the running job. Asio has fixed-size pools and no latest-only mode; BS::thread_pool has no queues or growth; Taskflow and oneTBB target compute graphs; the Windows pool and macOS dispatch queues fit but Linux has no equivalent.
- `SessionWorker` keeps its interface and becomes a queue on the pool. `SourceSession` posts teardown instead of blocking a thread.

With a baseline of one thread, the pool behaves as a single serial worker in the normal case, which fits disk writes (one serial resource, per-file order for free), Discord IPC, path validation and small CPU jobs. A baseband recording at 160 MB/s needs a bounded queue with a drop policy.

### 4.4 Later, separate

- rigctl server and receiver-directory probes on one polling (`select`) thread instead of a thread per client or probe.
- DSP task graph instead of thread per block (see `dsp-pipeline.md` §7).

## 5. Order

Before the next release: findings 1, 2 (minimal form), 3, 4 and the DAB constructor in 8, done (§2.1). Finding 6 deferred.
Next: `UI_THREAD()` asserts, `Published<T>` for `VFOManager` and radio, the pool with `SessionWorker` ported, findings 5, 9 and 10.
Later: receiver thread, input ring and FFT rework, `Param<T>` across DSP setters (finding 7), polling rigctl and probes.
