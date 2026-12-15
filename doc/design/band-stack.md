# Band stack

The band stack as built. Companion to `doc/research/band-stacking.md`, which
establishes from primary sources what a band-stack register contains (Icom
CI-V `1A 01`, Thetis `clsBandStackManager.cs`, Quisk `bandState`, Elecraft K4
`MA$`). Part 1 describes the band stack; Part 8 describes the data-layer seam.
Open findings and the proposed bucket-keyed model are in
[../todo/band-stack-model.md](../todo/band-stack-model.md).

**What is built.** Plan rows receive stable `band_id` values and collapse to
canonical selector keys, and each band ID owns exactly three rotating optional
entries. Entry 0 is always current: ordinary write-back updates it in place.
While any entry is empty, repeat tap rotates the prefix through the first empty
entry right, then stores the current VFO at entry 0. Thus `[A, empty, empty] + X`
becomes `[X, A, empty]`, and the next repeat with `Y` becomes `[Y, X, A]`. Once
full, repeat tap overwrites entry 0 and rotates all three entries right. A
register-list pick materializes an empty row without first overwriting the old
top, then promotes the selected row by rotating its prefix. A populated pick
stores the current VFO before promotion. Empty positions retain their slot
identity outside the rotated prefix. No current pointer is stored. Opening
resolves only inside the restored visible group without writing; lifecycle save
is additionally locked to the current service. The service-owned catalog and
shadow/dwell tracking proposed in the todo document are not built.

**Config keys.** Frequency-input preferences and memory state live in one
`frequencyMemory` subtree. The complete persisted layout is declared in
`gui/widgets/freq_memory.h` — no other file spells the key names out:

```text
frequencyMemory:
  version: 1
  page: "band" | "spectrum" | "keypad"
  selector: "band" | "spectrum"
  band:
    group: "ham" | "broadcast" | "air" | "marine" | "utility" | "all"
    preferredService: <BandService key>
    stackingRegisters: { <band ID>: [ <register|null>, ... x3 ] }
      <register>: { freq: <Hz number>, mode?: <canonical radio-mode string> }
  spectrum:
    activeRange: <spectrum range ID>
    lastFrequency: { <spectrum range ID>: <frequency> }
```

Keys outside this layout are ignored. Spectrum `activeRange` restores the
highlighted range. Register readers accept only the canonical mode string;
writes omit the field when no mode was recorded.

Terminology used throughout:

| Term | Meaning |
|---|---|
| **register** / **slot** | One stored `{frequency, mode}` position, IC-705 "Band Stacking Register" |
| **stack** | The ordered set of registers belonging to one band |
| **plan band** | An entry in `root/res/bandplans/*.json` — a display/navigation artefact |
| **recall** | Tuning (and setting mode) from a register |

---

## Part 1 — The current implementation

### 1.1 Architectural placement

The band stack is *application state*: it has to observe tuning that originates
anywhere (digit widget, mouse wheel, waterfall drag, VFO drag, keypad,
bookmarks, rigctl, QMX rig knob) and it has to be durable across a process that
may be killed without notice. So it is not part of the widget that draws it:

| Responsibility | Lives in |
|---|---|
| Digit widget | `gui/widgets/frequency_select.{h,cpp}` |
| F-INP keypad page | `gui/widgets/freq_input/keypad.cpp` |
| Band grid page | `gui/widgets/freq_input/bands.cpp` |
| Modal shell, page toggle | `gui/widgets/freq_input/dialog.cpp` |
| Band stack store | `gui/widgets/band_stack.{h,cpp}`, instance `gui::bandStack` |
| Persisted layout, lifecycle commit | `gui/widgets/freq_memory.{h,cpp}` |

The dialog's three parts share one module header, `gui/widgets/freq_input.h`,
which defines what a page is handed (`Context`, `Metrics`) and what it returns
(`Outcome`). Routing the keypad's result back through `Outcome` leaves
`keypad.cpp` with no `gui::`, `core::` or `config.h` dependency at all, so the
one page that is pure input handling is testable without an application around
it.

`gui::bandStack` is reachable from anything on the UI thread. Its callers are
the band grid (tap, long-press, register pick) and `freq_memory::commitCurrent()`,
which `core.cpp` runs at shutdown and from the lifecycle hook. Nothing polls the
tuning between those events; [band-stack-model.md](../todo/band-stack-model.md) proposes that and lists where each
P1 item drops in.

### 1.2 Keying: stable band IDs, not plan names

Registers are keyed by the stable band ID of the canonical `BandMapping` a plan
row resolves to (`gui/widgets/band_mapping.{h,cpp}`), not by the plan band's
name. Plan band names are neither unique within a plan nor stable across plans.
Seventeen of the 21 files in `root/res/bandplans/*.json` reuse at least one band
name; only ireland, slovakia and the two germany-mobile-* sets do not. The
thirteen most affected:

| Plan | Bands | Names used more than once | Worst |
|---|---|---|---|
| netherlands.json | 326 | 52 | `Maritime Mobile Service` ×9 |
| italy.json | 197 | 29 | `Mobile marittimo` ×15 |
| russia.json | 176 | 16 | `L-Band` ×6, `S-Band` ×6 |
| brazil.json | 106 | 14 | `CW, Digital` ×9 |
| republic-of-korea.json | 90 | 14 | `Amateur Station` ×12 |
| turkey.json | 46 | 6 | `70cm` ×4 |
| united-kingdom.json | 104 | 5 | `Aeronautical Mobile` ×13 |
| australia.json | 61 | 5 | `Shortwave Broadcast` ×15 |
| france.json | 85 | 4 | `Marine - HF` ×14 |
| china.json | 46 | 3 | `Shortwave Broadcast` ×15 |
| **general.json** (default) | 44 | 2 | `Shortwave Broadcast` ×15 |
| usa.json | 57 | 2 | `Shortwave Broadcast` ×14 |
| germany.json | 76 | 2 | `Aeronautical HF` ×12 |

A small count is not a small problem: general.json has just two duplicated
names, and one of them covers all fifteen shortwave broadcast segments, which
a name-keyed store would collapse into one three-slot stack. Names are also
region-specific (`40m Ham Band` / `40m - Radioamateur` / `Radioamatori 80m`),
so a name-keyed store would orphan every stack on a plan switch. Stable IDs
avoid both.

Plans also overlap: in general.json, `70cm Ham Band` (420–450 MHz) wholly
contains `PMR446` (446.0–446.2 MHz), and differently-named overlapping pairs
exist in 9 of the 21 shipped plans. Write-back therefore resolves the band to
store under through the visible service: `BandStack::resolveBandForServices()`
lets the preferred service win when it contains the frequency, and otherwise
takes the first match in another visible service.

### 1.3 The current register

Entry 0 of a band's three is its current register, so no separate pointer is
stored: ordinary write-back overwrites entry 0 in place, and only an explicit
band or register action rotates the array (the rules are under **What is
built** above, and in `BandRegisterSet`). This matches Icom ("when you change
the operating band or the Register, the previously operated frequency and mode
are stored") and Thetis (`UpdateCurrentWithLastVisitedData` overwrites in
place, never pushes): continuous tuning on one band consumes no slots, and a
repeat tap cycles the stack, as `BN$^;` does on the K4, `Next()` in Thetis and
the band key on Icom and Yaesu (note §5 gap 4).

Opening the active band's register list is a persistence checkpoint: it stores
the current VFO in entry 0 and then shows a frozen snapshot
(`BandRegisterPopupSnapshot`), so later radio changes do not rewrite the list
under the user. The popup holds the static canonical `BandMapping`, not a
plan-owned row, so a plan reload cannot invalidate it. If the selected VFO's
mode already matches the register's, `SET_MODE` is skipped, because the radio's
`selectDemodByID()` has no early-out and rebuilds the demodulator chain, which
is audible.

### 1.5 What is right and must be preserved

- **The layering.** Layer 2 (per-demod profiles: bandwidth, snapInterval,
  squelch, CTCSS, high-pass, de-emphasis, FM IF NR, noise blanker — stored at
  `config.conf[<vfo>][<demod>]` by the radio module) stays out of the register.
  That matches Icom, where the filter preset is keyed by mode rather than by
  stack slot. The note's "deliberately not recommended" list holds: no per-entry
  bandwidth, no second stack for a second VFO.
- **Reading the tune frequency**, `FrequencySelect::frequency` — the selected
  VFO's display-domain frequency — rather than the hardware centre. Correct, and
  the same choice Thetis makes (`BandStackEntry.frequency` is the VFO
  frequency).
- **The resolution order** memory → `def_freq` → band midpoint, and mode from
  memory → `def_mode` → convention. `BandStack::heuristicMode()` encodes the
  same (band × mode-family) → exact-variant matrix the K4 exposes as `MA$`,
  including the documented "LSB for 160/80/40 m, USB above" convention.
- **Range-filtering the grid** by `limitFreq`/`minFreq`/`maxFreq` in the display
  domain, and the tap-vs-long-press gesture split with a motion slop test.
- **The register list popup** as the long-press surface — it just needs actions.

---

## Part 8 — The data-layer seam

The band-stacking data layer is `gui::bandStack` (`band_stack.{h,cpp}`),
separate from the frequency-input widget. Everything in Parts 2–4 lands on this
seam without touching the widget layer except to render new affordances.

### 8.1 Division of responsibility

The widget renders band keys and register lists and reports user gestures;
every *decision* — which register, which frequency, which mode, what to write
back, what a first visit means — is made in `BandStack`, which the rest of the
app can also reach.

Not in it yet: the bucket table, the poll-based shadow, the dwell timer, GEN,
locks, per-band display and the snap interface command, all proposed in
[band-stack-model.md](../todo/band-stack-model.md). None of them require re-cutting this seam.

### 8.2 Why the seam is not a passive store

A passive store — `getRegisters(band)` / `putRegister(band, freq, mode)` —
would leave band selection's orchestration in the widget. That orchestration
**is** the state machine (write-back, then target resolution, then mode and
snap application), and everything later — the shadow, the dwell timer, the
display state — would have nowhere to live except the widget.

So the cut is by *direction of information*:

> The widget expresses **intent**; the data layer **decides and acts**.

Widget → data layer: `selectBand()`, `selectLegacySegment()`,
`openRegisters()`, `recallRegister()`. Data layer → world: request a tune, set
the mode, set the snap.

### 8.3 How the data layer tunes

`BandStack` follows `frequency_manager::applyBookmark()`: it applies the
recalled mode and channel spacing first, then calls
`tuner::tune(TUNER_MODE_NORMAL, vfoName, frequency)` directly. Band selection
runs on the UI thread, so no deferred mailbox or private tuning wrapper is
needed. The ordering matters because a mode change may rebuild the demodulator
and alter the VFO reference or bandwidth.

It does not tune by writing the widget's own state (`setFrequency()` plus
`frequencyChanged = true`): the band picker is drawn after `MainWindow::draw()`
consumes that flag, so the request would wait a frame, and a recalled mode
change can reconfigure the VFO in between, whose handling clears
`frequencyChanged` and drops the recall.

### 8.4 Where the pieces live

| Piece | Lives in |
|---|---|
| Registers, band selection, recall, popup snapshot, lifecycle commit, mode heuristic, mode and snap application | `band_stack.{h,cpp}` |
| Band grid page, category row, label helpers (`mhzExact()`, `wavelengthToken()`, `mhzLabel()`, `centeredLabel()`) | `freq_input/bands.cpp` |
| Keypad page | `freq_input/keypad.cpp` |
| `segButton()`, shared with the page toggle | `gui/widgets/simple_widgets.h` |
| Haptic feedback | the widget's two gesture handlers, so `band_stack.cpp` needs neither `android_backend.h` nor its `#ifdef` |

The widget makes no module-com calls and does not touch
`gui::waterfall.vfos`. It still includes `radio_interface.h` transitively,
because `band_stack.h` does: `BandRegister::mode` *is* a `RADIO_IFACE_MODE_*`,
and the widget names a mode for display. Mode names come from the canonical
table in `radio_interface.h` (`radioModeName()` / `radioModeFromName()`); see
`doc/design/radio-modes.md`.

### 8.5 The header

`band_stack.h` is the reference. Its shape: `BandRegister` (`freq`, `mode`),
`BandRegisterSet` (three optional slots with the rotation rules), the frozen
`BandRegisterPopupSnapshot` and the pure `prepareBandRegisterPopup()`
transition that `band_register_set_tests` covers, and the `BandStack` class
with an explicit UI-thread-only threading contract: nothing in it is called
from the tune path, so rigctl's network thread (`doc/design/threading.md` §3)
never reaches this state — the current frequency is sampled, never pushed in.

**Why a class rather than free functions,** given the config is the store: the
state P1 adds next — the shadow and the dwell timer — is per-application state
that must be reachable from `MainWindow::draw()`, `core.cpp`'s shutdown and the
Android pause handler. `WaterfallAutoRange` is the in-tree precedent: also
small, also a class because it owns a latch and a timer and is driven from the
frame loop.

### 8.6 Instance and build wiring

- `core/src/gui/widgets/band_stack.{h,cpp}` — beside `bandplan.{h,cpp}` and
  `band_mapping.{h,cpp}` because all three jointly interpret band-plan rows,
  stable identities and the selector's band-memory behavior.
- `gui.h`: `SDRPP_EXPORT BandStack bandStack;` alongside `freqSelect`. Exported
  because out-of-tree consumers will want it (rigctl band select).
- `core/CMakeLists.txt` needs no entry — `file(GLOB_RECURSE SRC "src/*.cpp")`
  picks it up, including `widgets/freq_input/`. The glob has no
  `CONFIGURE_DEPENDS`, so adding a source file requires a CMake re-configure
  before it is built.

### 8.7 Plan resolution

Both the band grid and the data layer read `gui::waterfall.bandplan`, the app's
resolved plan, set by `bandplanmenu::init()` (`menus/bandplan.cpp`) and updated
by the plan combo. So the grid and the waterfall ruler always show the same
plan, including when `conf["bandPlan"]` names a plan that is not loaded (both
fall back to `bandplanNames[0]`), and no call threads the plan through. The band
grid is independent of the `bandPlanEnabled` toggle: that flag controls
visibility, not the pointer.

