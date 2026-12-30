# QMX Source Module — Frequency & Mode Synchronization

## Overview

The `qmx_source` module bridges a QRP Labs QMX transceiver with SDRIAK.
QMX provides IQ audio samples (via USB audio) and a Kenwood TS-480–style
CAT control interface (via USB CDC serial).  The module must keep three
frequency domains in agreement:

| Domain | Description |
|--------|-------------|
| **QMX rig frequency** | The frequency reported by QMX via CAT (`IF;`, `FA;`). This is the "radio dial" frequency. |
| **IQ center frequency** | The center of the SDRIAK waterfall / IQ stream. Offset from the rig frequency by a fixed IF offset (12 kHz) plus a mode-dependent CW offset. |
| **SDRIAK VFO frequency** | The frequency of the currently selected SDRIAK demodulator VFO. Only relevant when "Sync VFO" is enabled. |

The relationship between rig and IQ center is:

```
iq_center = rig_freq - offset(status)
```

where

```
offset(status) = 12000                            (SSB, DIGI, AM)
               = 12000 + cw_offset                (CW)
               = 12000 - cw_offset                (CW-R)
```

`cw_offset` defaults to 700 Hz if not yet polled from the QMX menu.

The inverse:

```
rig_freq = round(iq_center + offset(status))
```

When RIT is enabled, the effective receive frequency is:

```
effective_rig_freq = rig_freq + rit_hz
```

See `qmxRigToIqOffset()`, `rigFrequencyToCenterFrequency()`,
`centerFrequencyToRigFrequency()`, `effectiveReceiveRigFrequency()` in
`src/FreqModeSync.cpp`.

---

## Threading Model

```
┌──────────────────────────────────┐
│  GUI thread                      │
│                                  │
│  tune()                          │  ← the IQ center changed
│    └─ sync.onIqCenterChanged()   │  → setFrequency()
│                                  │
│  frameDraw()                     │  ← MainWindow::onFrameDraw
│    └─ sync.tick()                │  → tuner::tune(), setMode()
│                                  │
└──────────────────────────────────┘
     │ command queue     ▲ CatStatusMailbox
     ▼                   │
┌──────────────────────────────────┐
│  CatPoller thread                │
│                                  │
│  pollLoop()                      │
│    ├─ send queued commands       │
│    ├─ sendCommand()              │
│    ├─ readResponsesFor()         │
│    └─ publishBatch()             │
│         └─ statusHandler()       │  → sync.onStatusReceived()
│                                  │
└──────────────────────────────────┘
```

**Key invariant:** Only the CatPoller thread touches the serial port while it
runs.  The GUI thread enqueues a command with `CatPoller::enqueueCommand()` and
**waits** for the returned `std::future<bool>`, which resolves once the poller
has sent the command.  The poller sends commands between two poll cycles, thus
a command can hold up the frame for the rest of the cycle: the poller reads
responses for up to 120 ms.

Status snapshots cross the threads through `CatStatusMailbox`, which holds the
latest one only.  The GUI thread never waits for it: if the poller is just
writing, `tick()` returns and reads the snapshot in the next frame.

---

## Position in the Frame

`frameDraw()` is bound to `MainWindow::onFrameDraw` and runs once per frame,
whether or not the source panel is visible.  `MainWindow::draw()` works in this
order:

1. It handles the user's VFO moves, the frequency entry and the dragged
   frequency scale.  Through `tuner::tune()` they reach `tune()`, which sends
   the new frequency to QMX and stores it in the cached status.
2. `onFrameDraw` → `tick()`: applies what QMX reported.
3. It draws the menu and the waterfall.

**Do not move `tick()` to another place, a timer or `uiTick`:**

- After step 1, the user's change is already in the cached status, and an older
  report from QMX is suppressed.  A report applied before it would move the VFO
  from under the user's input.
- Before step 3, the center frequency, VFO and mode set by QMX are shown in the
  same frame.  Applied later, the waterfall would be drawn once with the old
  frequency.

The mouse wheel and arrow keys over the waterfall are handled at the end of the
frame, after step 3, and take the same path through `tune()`.

Without a frame, on a minimized window or a dark screen, nothing is
synchronized.  The mailbox then keeps the latest report for the next frame.

---

## CAT Polling

`CatPoller::pollLoop()` runs continuously on its own thread while streaming:

| Command | Interval | Replies | Purpose |
|---------|----------|---------|---------|
| `IF;` | 100 ms | 1 | Primary status: freq, RIT, TX, mode, VFO, split |
| `SM;` or `PC;SW;` | 250 ms | 1 or 2 | S-meter (RX) or power+SWR (TX) |
| `FA;FB;FT;` | 1 s | 3 | VFO A/B frequencies, TX VFO |
| `MMCW\|CW offset;` | 5 s | 1 | CW offset from QMX menu |
| `PL;` | 100 ms, with `IF;` | 1 | Synthesizer registers for the birdie suppressor. Not while transmitting, not together with the menu query (both failures read `?;`), every 10 s if the firmware does not know it |

Responses are parsed by `QmxCatStatusParser` into a sticky `QmxStatus`
struct.  Fields are never cleared between poll cycles — once a field is
learned (e.g., mode from the first IF response), it persists until
overwritten by a subsequent response.  `beginBatch` / `publishBatch`
group responses per poll cycle; a status callback fires per batch if
anything changed or an IF response was seen.

### CAT Setter Commands

Setter commands (`FA<freq>;`, `FB<freq>;`, `MD<mode>;`, `Q9<0|1>;`) produce **no
response** from QMX when well-formed.  A malformed command returns `?;`.
Because setters produce no response, the poller drains the command queue
and sends them without adjusting `expectedReplies`.  It then clears the affected
fields of its sticky status and waits 10 ms, so that the next poll does not
return the old values.

The frequency goes to the active receive VFO, with `FA` or `FB`.

---

## Birdie Suppressor

`qmx::BirdieSuppressor` runs on the audio thread, between copying the samples
and `stream.swap()`.  It needs the exact LO, thus the PLL registers and not the
dial frequency.  The CAT thread hands them over through a `LatestValue`
mailbox; the audio thread never waits for it.  `tune()` publishes an invalid
setting, which bypasses the suppressor until the next `PL;` response.  A changed
setting restarts it: 0.2 s bypass (audio lags the CAT response), 0.26 s of
measuring, then subtraction.  Transmitting resets it.

---

## Synchronization

`FreqModeSync` keeps `m_status`, a copy of the QMX status owned by the GUI
thread.  It is the single source of truth for frequency and mode.  Nothing is
synchronized before QMX has reported its frequency.

The `syncVfo` flag ("Sync VFO" checkbox) selects what follows QMX: only the IQ
center frequency, or also the selected VFO and its mode.

### SDRIAK → QMX: frequency (`onIqCenterChanged`)

Called by `tune()` whenever the IQ center frequency changes:

1. Convert the new center to a rig frequency.  If it is the cached one, stop.
2. Send it with `setFrequency()`.  If that fails, the cached status stays.
3. Store it in the cached status, as if QMX had confirmed it already, and
   suppress the frequency of reports delivered so far.

### QMX → SDRIAK: frequency (`tick`)

If a report changed the frequency and the corresponding center differs from the
current one by at least 1 Hz:

- With `syncVfo`, a selected VFO that is not at the rig frequency yet is tuned
  with `tuner::tune(TUNER_MODE_NORMAL, vfoName, rigFreq)`.  The center follows,
  because the VFO is locked to it.
- Otherwise `tuner::tune(TUNER_MODE_IQ_ONLY, "", centerFrequency)` moves the
  center only.

### VFO locked to the center

With `syncVfo`, `tuner::lockVFOtoCenter()` holds the selected VFO at
`offset(status)` from the IQ center, where QMX demodulates.  Moving the VFO thus
moves the center, and `onIqCenterChanged()` is the only way to QMX.  Until QMX
has reported its mode, the plain 12 kHz offset is used.  In normal tuning mode
the VFO moves by a click and not by dragging.

### Mode (`tick`, only with `syncVfo`)

Runs if the selected VFO belongs to a `radio` module and its mode differs from
the cached QMX mode:

- **QMX reported a new mode:** lock the VFO at the new offset and set the mode of
  the radio module.
- **The user changed the mode in SDRIAK:** store it in the cached status, send it
  with `setMode()`, suppress the mode of reports delivered so far, and retune if
  the offset changed.
- **CW and CW-R:** the sign of the CW offset configured in QMX decides which of
  the two is available.  The other one is set back.  Without a known CW offset,
  neither is sent.
- **A mode that QMX does not have** is refused by `setMode()`.  The radio module
  keeps its mode; the call that should set it back passes the current mode.

#### Mode Mapping

| QMX Mode | Radio Interface Mode |
|----------|---------------------|
| `LSB` | `RADIO_IFACE_MODE_LSB` |
| `USB` | `RADIO_IFACE_MODE_USB` |
| `CW` | `RADIO_IFACE_MODE_CW` |
| `CW-R` | `RADIO_IFACE_MODE_CWR` |
| `AM` | `RADIO_IFACE_MODE_AM` |
| `DIGI`, `FM` | Not mapped (ignored) |

QMX firmware implements AM, so it is a full peer of the SSB/CW modes in both
directions: `MD5;` is sent for it, and an `MD5` / `IF` response switches the
SDRIAK radio to AM.  `FM` is still only parsed for Kenwood MD compatibility —
QMX has no FM mode to switch to, so `encodeModeCommand()` refuses it.

In AM the QMX dial frequency is the carrier, which is also where the SDRIAK AM
demodulator places its VFO, so AM uses the plain 12 kHz IF offset with no
mode-specific correction.

---

## Feedback Loop Prevention

```
SDRIAK sets freq → QMX echoes back → SDRIAK re-applies → ...
```

1. **The cached status is updated at once** when a command is sent.  A report
   with the same value then changes nothing, and `tuner::tune()` called by
   `tick()` ends in `onIqCenterChanged()` with the cached rig frequency, which
   sends nothing.
2. **Reports that predate a command are suppressed.**  Reports are numbered.
   After a command, `CatStatusMailbox` drops the frequency or the mode of every
   report delivered so far, and keeps their other fields.
3. **The poller clears the field** it has sent from its sticky status and gives
   QMX 10 ms, so that no later report repeats the old value.
4. **Comparison in whole Hz.**  The IQ center is a `double`, the rig frequency an
   `int64_t`.  `std::llround()` hides the difference below 1 Hz, which is the
   precision of QMX.
5. **No frequency is synchronized while transmitting**, in either direction.

With nobody tuning, reports change nothing, no command is sent and the tuner is
not called.

---

## SDRIAK APIs Used

| API | Purpose |
|-----|---------|
| `tuner::tune(TUNER_MODE_IQ_ONLY, "", freq)` | Set IQ center frequency without moving VFOs |
| `tuner::lockVFOtoCenter(offset)`, `tuner::unlockVFO()` | Hold the VFO at the offset where QMX demodulates |
| `tuner::tune(TUNER_MODE_NORMAL, vfoName, freq)` | Set VFO to absolute frequency, scrolling waterfall if needed |
| `gui::waterfall.selectedVFO` | Name of the currently selected VFO |
| `gui::waterfall.getCenterFrequency()` | Current IQ center frequency |
| `sigpath::vfoManager.getOffset(name)` | VFO offset from waterfall center |
| `sigpath::vfoManager.vfoExists(name)` | Check if VFO still exists |
| `core::modComManager.getModuleName(name)` | Get module type for a VFO (e.g., `"radio"`) |
| `core::modComManager.callInterface(name, cmd, in, out)` | Call radio module to get/set mode |

---

## Configuration

Persisted in `qmx_source_config.json`:

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `frequency` | `double` | `7000000.0` | Last IQ center frequency |
| `syncVfo` | `bool` | `false` | Enable VFO + mode sync |
| `audioDevice` | `string` | `""` | Selected audio device (desktop) |
| `serialPort` | `string` | `""` | Selected CAT serial port (desktop) |
| `device` | `string` | `""` | Selected USB device (Android) |
| `suppressBirdies` | `bool` | `false` | Enable the birdie suppressor |
| `suppressorTime` | `float` | `10.0` | Time constant of the birdie suppressor in seconds |

---

## File Map

| File | Role |
|------|------|
| `src/main.cpp` | SDRIAK module: UI, sample forwarding, calls into the synchronization |
| `src/FreqModeSync.h/.cpp` | Frequency and mode synchronization |
| `src/CatStatusMailbox.h` | Hands the latest status to the GUI thread, suppresses outdated fields |
| `tests/cat_status_tests.cpp` | Tests of the CAT status path |
| `libqmx/src/CatPoller.h/.cpp` | CAT poll loop, command queue, response batching |
| `libqmx/src/QmxCatStatus.h/.cpp` | CAT response parser, sticky `QmxStatus` accumulation |
| `libqmx/src/SerialCat.h/.cpp` | Serial port transport (`CatTransport` impl for desktop) |
| `libqmx/include/qmx/QmxDevice.h` | Public API: `QmxDevice`, `QmxStatus`, `QmxMode` |
