# UI synchronization issues

**Status:** The shared UI dispatcher handles rigctl frequency changes and
playback requests. Rigctl mode, bandwidth and recorder commands still run on
the network thread. See [the UI dispatcher](#6-the-ui-dispatcher) for the API.

Upstream issue: **[#1437 — `CompareWithCurrentState()` assertion fail /
"PushItemFlag/PopItemFlag Mismatch!"](https://github.com/AlexandreRouma/SDRPlusPlus/issues/1437)**

---

## 1. Root cause

`rigctl_server` runs its command handler on the **networking thread**
(`clientHandler` → `dataHandler` → `commandHandler`). The handler still flags
the hazard:

```
// misc_modules/rigctl_server/src/main.cpp
// NOTE: THIS STUFF ISN'T THREADSAFE AND WILL LIKELY BREAK.
```

ImGui and the GUI/waterfall state it reads are single-threaded. When a rigctl
command mutates that state **while the GUI thread is mid-render**, invariants
break. The reported assertion is one visible symptom; the underlying problem is
a whole class of unsynchronized cross-thread access.

`F`/`\set_freq` and `\start`/`\stop` post their work to the UI dispatcher
(section 6). The paths in section 4 still change state from the network thread.

## 2. The reported crash

`RadioModule::menuHandler()` (GUI thread) gates `beginDisabled`/`endDisabled`
pairs on two members:

- noise blanker pair — guard `nbEnabled`
- FM-IF-NR pair — guard `FMIFNREnabled` (inside `if (selectedDemodID == NFM)`)

A rigctl **`M` / `\set_mode`** → `callInterface(SET_MODE)` → `selectDemodByID()`
→ `selectDemod()` rewrites those members (reset to `false`, then reloaded from
config) on the network thread. If a guard is read twice and the value flips
between the `begin` read and the `end` read, one `PushItemFlag` leaks and the
ImGui stack assertion fires at frame end. The race window is tiny, so it shows
up only after long rigctl sessions, and only with `set_mode`: `F`/set_freq goes
through the waterfall path, not this menu.

## 3. Mitigations in the radio and DSP code

- **FrequencyXlator** publishes its phase increment lock-free. `setOffset()`
  stores the `(cos,sin)` phasor as a packed `uint64_t` `std::atomic` with
  `static_assert(is_always_lock_free)`, and `process()` snapshots it once per
  buffer. The DSP worker runs `process()` without `ctrlMtx` (section 5), so a
  plain write could tear the phasor.
- **Radio menu** snapshots `nbEnabled`/`FMIFNREnabled` once per frame in
  `menuHandler` and drives both the guard pair and the `Checkbox` from the
  local. The members are `std::atomic<bool>`, so the cross-thread read is
  defined.

These close the reported trigger, not the class.

## 4. Paths still on the network thread

- **`M`/`\set_mode`** calls `RADIO_IFACE_CMD_SET_MODE` and
  `RADIO_IFACE_CMD_SET_BANDWIDTH` directly. The radio menu tolerates this
  (section 3); other state that `selectDemod()` rewrites is not audited.
- **Recorder module** — `misc_modules/recorder/src/main.cpp` reads `recording`
  twice around `beginDisabled`/`endDisabled` pairs. Rigctl `AOS`/`LOS` →
  `RECORDER_IFACE_CMD_START/STOP` → `start()`/`stop()` flips `recording` from
  the network thread. **Same crash class as section 2.**
- **meteor_demodulator** — reachable through the same recorder commands.
- **Reads** (`f`, `m`, `\dump_state`, …) read waterfall and VFO state directly
  under the module's own mutexes, which the GUI thread does not take.

Patching each `beginDisabled` guard is fragile to future menu edits. These
paths need to go through the dispatcher.

## 5. DSP control writes

A sweep of `core/src/dsp` for "worker `process()` reads a control-written
member" found:

- **Crash class (buffer/taps/pointer swaps read by the worker):** all correctly
  guarded by `tempStop()` (worker joined before mutation) — `fir::setTaps`, all
  resamplers, `power_decimator`, `rrc_interpolator`, etc. No lurking crashes.
- **Genuinely harmful (multi-word value torn as a unit):** only
  `FrequencyXlator`, which publishes its phase increment atomically
  (section 3). Nothing else stores a control-written complex phasor or small
  struct that the worker reads as a unit.
- **Benign (pervasive):** dozens of single aligned scalars (volume, alpha, AGC
  gains, squelch level, deviation …) written under an ineffective `ctrlMtx` and
  read live. UB on paper, but an aligned word doesn't tear on any target SDRIAK
  ships to. Not worth per-field atomics.

`ctrlMtx` note: taking it in a setter serializes control calls against each
other and against `tempStop`/`tempStart`, but does **not** synchronize against
the running worker (the worker loop `while (run() >= 0) {}` never holds it). It
cannot, because `tempStop`→`doStop` **joins** the worker while holding
`ctrlMtx`; if the worker took `ctrlMtx` every `reset()`/`setInput()` would
deadlock. Cross-worker synchronization is therefore either `tempStop` (join) or
a dedicated mutex the worker honors (e.g. `filterMtx` in `rx_vfo.h`), never
`ctrlMtx`.

## 6. The UI dispatcher

[`gui::UiDispatcher`](../../core/src/gui/ui_dispatcher.h) moves short UI state
changes from worker threads onto the app thread. Include `gui/ui_dispatcher.h`
and call `gui::uiDispatcher().post(task)`. Tasks run between frames, before any
widget draws, so a task may change state that widgets read that frame.

### Lifetime and thread affinity

- `core.cpp` calls `open()` on the app thread before `MainWindow::init()` and
  `close()` after the render loop returns. `open()` records the UI thread and
  increments `generation()`; `close()` increments it again, stops accepting
  posts and discards pending tasks.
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
`ALooper_pollOnce` for up to 250 ms. The dispatcher's wake handler
(`setWakeHandler`) calls `ALooper_wake` when a post makes the queue non-empty,
so a task posted from rigctl or a source worker runs within one loop pass. The
JNI sleep and back callbacks wake the loop the same way.

The selected source's `uiTick` runs once per loop pass. A drawn frame runs it
in `MainWindow::draw()` after VFO moves and the re-centring they trigger, so
sources that follow the VFOs see the frame's final state. A pass without a
frame (no window, paused or dark rendering, minimized desktop window) runs it
at the end through `MainWindow::serviceSourcesWithoutFrame()`, so first-IQ
timeouts, reconnects and worker results do not wait for rendering. Ticks must
not call ImGui or GL. Without a frame, the Android loop runs them at least
every 250 ms. `onFrameDraw` callbacks still run only with a frame.

### Diagnostics

The Debug menu shows pending tasks, the queue peak, the oldest task's age, the
last pass time, the longest task, the longest queue wait, and the rejected,
failed and budget-yield counts.

### Users

- `rigctl_server`: `F`/`\set_freq` (`tuner::tune`) and `\start`/`\stop`
  (`MainWindow::setPlayState`).
- `scanner`: search results computed on its worker.
- `file_source` and `PathPicker` (file and folder dialogs): dialog and
  validation results, posted with the generation captured at request time.

Keep widget calls in frame callbacks and keep worker requests asynchronous.
There is no blocking call into the UI thread: a worker waiting on the UI could
stall for as long as the app is paused.

## 7. Remaining work

1. Route the remaining `rigctl_server::commandHandler` operations through
   the dispatcher, preserving each connection's command and reply order.
   Reads write their reply from inside the task.
2. Apply the same to the recorder path (AOS/LOS) and audit source-module menus
   and meteor_demodulator for the twice-read-guard pattern.
3. Route other worker calls to `tuner::tune` through the dispatcher.
4. Consider moving `qmx_source::FreqModeSync` onto the dispatcher while keeping
   its latest-value coalescing.
