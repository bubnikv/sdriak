# Threading

How work crosses threads in SDRIAK today. Proposals for changing it, and the
open issues, are in [threading-review.md](../todo/threading-review.md); the
longer-term control architecture is proposed in
[ui-control-and-presentation.md](../todo/ui-control-and-presentation.md). The DSP
threads and their hand-offs are in [dsp-pipeline.md](dsp-pipeline.md).

## 1. Rules

- **The UI thread owns** ImGui, the waterfall, the centre frequency and the
  VFOs in `sigpath::tuningModel` (the centre is readable from any thread), the
  `VFOManager` bookkeeping, the radio's demodulator selection and every
  module's menu state. Other threads change it only by posting to the UI
  dispatcher (§2), or through an API that hands itself over
  (`MainWindow::setPlayState()`).
- **The play state** belongs to
  [`sources::playbackSession()`](../../core/src/signal_path/playback_session.h),
  on the UI thread. The main window shows it and sends play and stop; a source
  that starts asynchronously reports to it through `sources::PlaybackRequest`.
  Other threads may read `isPlaying()` only. The headless server does not use
  the session.
- **Network and worker threads** never call into the GUI, never take the
  waterfall's `buf_mtx`, and never wait for the UI. Results reach the UI as a
  post, a `LatestValue<T>` snapshot the UI takes, or session state the
  selected source's `uiTick` polls.
- **DSP threads** see control values only through atomics, lock-free
  hand-offs, or a block stopped with `TempStop` (§4). Display data goes to
  widgets with `tryWrite()`/`FrameTap`, which drop rather than wait.
- **Menus read a cross-thread value once per frame** when it decides a pair
  of calls (`beginDisabled`/`endDisabled`, `PushStyleColor`/`PopStyleColor`).
  A value that changes between the two reads unbalances the ImGui stack and
  asserts at frame end (upstream #1437).
- **Background jobs** run on a `SessionWorker` (one serial thread, the latest
  waiting job replaces the previous one); `SourceSession` adds connection
  ownership and worker-side teardown for network sources.

## 2. The UI dispatcher

[`gui::UiDispatcher`](../../core/src/gui/ui_dispatcher.h) moves short UI state
changes from worker threads onto the app thread. Include `gui/ui_dispatcher.h`
and call `gui::uiDispatcher().post(task)`. Tasks run between frames, before any
widget draws, so a task may change state that widgets read that frame.

### Lifetime and thread affinity

- `core.cpp` calls `open()` on the app thread before `MainWindow::init()` and
  `close()` after the render loop returns. `open()` records the UI thread and
  increments `generation()`; `close()` increments it again, stops accepting
  posts and discards posted tasks. Tasks held back by `postAt()` stay.
- The dispatcher object lives until process exit, so a worker can still post
  during shutdown; such posts are rejected.
- In headless server mode the dispatcher is never opened and every post is
  rejected.
- `MainWindow::runOnUiThread()` runs the task inline on the UI thread and posts
  it otherwise.

### Posting

`post(task, expectedGeneration)` queues in FIFO order and returns false when:

- the task is empty;
- posting is disabled (the dispatcher is closed);
- 1024 tasks are already queued (`kMaxPendingTasks`);
- `expectedGeneration` is given and no longer matches `generation()`.

A worker that captures `generation()` when it starts and passes it with its
completion cannot deliver into a later UI lifetime. Callers that must report
rejection check the return value: rigctl answers `F` with `RPRT -9` when the
post fails. Each rejection reason is logged at most once per second
(`kLogInterval`) with the running total.

Tasks capture values, or check a weak reference or generation of their owner
before acting. `close()` does not cancel per owner. Tasks may run while the
app has no window (Android in the background), so they must not call ImGui or
GL.

### Timers

`postAt(when, task)` holds a task back until `when`; the first drain at or after
that time queues it behind the tasks already waiting. Held tasks have their own
limit of 1024 and are not counted as pending. `withdraw(id)` removes one before
its time.

A module uses [`gui::UiTimer`](../../core/src/gui/ui_timer.h), which owns its
callback: stopping, restarting or destroying the timer cancels the wait.
A wait outlives `close()`: modules live on when Android restarts the UI in the
same process, and the callback runs after the next `open()`. A timer fires once;
work that repeats starts the timer again from its callback, so intervals missed
during a pause are not caught up. The callback runs before the frame, ahead of
the frame's input handling, and also without a frame.

Android stops playback when the user leaves the app, and may end the process
then. Timers go on: a deadline must hold, and a frozen process runs an overdue
one once when it continues. A module that has no use for its work in that time
handles [`gui::onAppSuspended()`](../../core/src/gui/app_suspension.h):
`rigctl_client` pauses its timer, `websdr_view` releases its receivers. The dark
sleep phase is no suspension.

Which mechanism for what:

| Need | Use |
|---|---|
| A worker has a result | `post()` |
| Something is due at a time | `UiTimer` |
| The selected source's service, after the frame's VFO moves | `uiTickHandler` |
| A place in the frame after input handling and before drawing | `MainWindow::onFrameDraw` |

`qmx_source` depends on that place of `onFrameDraw`: the user's tuning of the
frame has reached the rig, and a change made on the rig is on the screen in the
same frame.

### Draining

The GLFW loop calls `drain()` after `glfwPollEvents()` on every pass, whether
or not the window draws a frame, so a minimized window still drains. The
Android loop drains on every pass, with or without a window or EGL display.

`drain(256, 1 ms)` takes at most 256 tasks that were queued when the pass
started; tasks posted during the pass wait for the next one. The budget is
checked before each task, so one slow task can exceed it but no further task
starts. A pass stops early if a producer holds the lock (`try_lock`) or if the
generation changes. Tasks run outside the lock. `drain()` returns true when
tasks may still be queued.

### Exceptions

A task that throws is counted as failed and the pass continues. The exception
text (`what()`, or "unknown exception") is logged at most once per second; the
next logged line reports how many failures were not logged.

### Android

Posting stays enabled for the whole UI lifetime, also between
`APP_CMD_TERM_WINDOW` and `APP_CMD_INIT_WINDOW`. While no frame is drawn
(no window, paused rendering, or the dark sleep phase), the loop blocks in
`ALooper_pollOnce` for up to 250 ms, or until the next timer is due
(`untilNextDue()`). The dispatcher's wake handler
(`setWakeHandler`) calls `ALooper_wake` when a post makes the queue non-empty,
so a task posted from rigctl or a source worker runs within one loop pass. The
JNI sleep and back callbacks wake the loop the same way.

The selected source's `uiTick` runs once per loop pass. A drawn frame runs it
in `MainWindow::draw()` after VFO moves and the re-centring they trigger, so
sources that follow the VFOs see the frame's final state. A pass without a
frame (no window, paused or dark rendering, minimized desktop window) runs it
at the end through `MainWindow::serviceSourcesWithoutFrame()`, so first-IQ
timeouts, reconnects and worker results do not wait for rendering. That call
also takes the server spectra that are due, which the scanner needs. Ticks must
not call ImGui or GL. Without a frame, the Android loop runs them at least
every 250 ms. `onFrameDraw` callbacks still run only with a frame.

### Diagnostics

The Debug menu shows pending tasks, the queue peak, the oldest task's age, the
last pass time, the longest task, the longest queue wait, and the rejected,
failed and budget-yield counts.

### Users

- `rigctl_server`: `F`/`\set_freq` (`tuner::tune`), `M`/`\set_mode` (mode and
  bandwidth), `AOS`/`LOS` (recorder and meteor_demodulator start/stop) and
  `\start`/`\stop` (`MainWindow::setPlayState`).
- `scanner`: search results computed on its worker.
- `file_source` and `PathPicker` (file and folder dialogs): dialog and
  validation results, posted with the generation captured at request time.

Keep widget calls in frame callbacks and keep worker requests asynchronous.
There is no blocking call into the UI thread: a worker waiting on the UI could
stall for as long as the app is paused.

## 3. rigctl

The server's command handler runs on its network thread. Every command that
changes state is posted to the UI dispatcher:

- **`F`/`\set_freq`** runs `tuner::tune`;
- **`M`/`\set_mode`** runs `RADIO_IFACE_CMD_SET_MODE` and
  `RADIO_IFACE_CMD_SET_BANDWIDTH`; the job checks that the radio still exists;
- **`AOS`/`LOS`** run `RECORDER_IFACE_CMD_START/STOP` or the
  meteor_demodulator equivalents;
- **`\start`/`\stop`** run `MainWindow::setPlayState`.

A rejected post answers `RPRT -9`. Otherwise the reply is sent at once, before
the job runs; the pending values below make an `m` straight after `M` (or `f`
after `F`) return the new value anyway.

Still on the network thread, made safe without waiting for the UI:

- **`f`** returns the frequency a pending `F` queued, otherwise the waterfall
  centre frequency (atomic) plus the VFO offset (`VFOManager::getOffset()`,
  which holds the map lock so a VFO deleted meanwhile cannot be read). During a
  GUI retune the two may come from different moments for one poll.
- **`m`** returns the mode and bandwidth a pending `M` queued, otherwise the
  radio's mode from `GET_MODE`, which the radio answers from atomics without
  touching its demodulator pointer, and the VFO bandwidth under the map lock.
- A pending value is tied to the VFO it was set for and expires after 2 s, in
  case the dispatcher discarded the job.
- `\dump_state` and the other fixed replies touch no shared state.

## 4. Control writes to DSP blocks

What a worker's `process()` may read of a value a control thread writes:

- **Crash class (buffer/taps/pointer swaps read by the worker):** all correctly
  guarded by `tempStop()` (worker joined before mutation) — `fir::setTaps`, all
  resamplers, `power_decimator`, `rrc_interpolator`, etc. No lurking crashes.
- **Genuinely harmful (multi-word value torn as a unit):** only
  `FrequencyXlator`, which publishes its `(cos, sin)` phase increment as one
  packed `uint64_t` atomic and snapshots it once per buffer. Nothing else stores a control-written complex phasor or small
  struct that the worker reads as a unit.
- **Benign (pervasive):** dozens of single aligned scalars (volume, alpha, AGC
  gains, squelch level, deviation …) written under an ineffective `ctrlMtx` and
  read live. UB on paper, but an aligned word doesn't tear on any target SDRIAK
  ships to. `NoiseBlanker::setRate()` writes two related fields that can be
  read half-updated. [threading-review.md](../todo/threading-review.md) §4.1
  proposes replacing these locks with atomic parameters read once per block.

`ctrlMtx` note: taking it in a setter serializes control calls against each
other and against `tempStop`/`tempStart`, but does **not** synchronize against
the running worker (the worker loop `while (run() >= 0) {}` never holds it). It
cannot, because `tempStop`→`doStop` **joins** the worker while holding
`ctrlMtx`; if the worker took `ctrlMtx` every `reset()`/`setInput()` would
deadlock. Cross-worker synchronization is therefore either `tempStop` (join) or
a dedicated mutex the worker honors (e.g. `filterMtx` in `rx_vfo.h`), never
`ctrlMtx`.

