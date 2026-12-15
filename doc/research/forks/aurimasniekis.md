# aurimasniekis/SDRPlusPlus

Assessment of [aurimasniekis/SDRPlusPlus](https://github.com/aurimasniekis/SDRPlusPlus)
against this fork. Reviewed 2026-08-09.

## The fork at a glance

| | |
|---|---|
| Created / last push | 2026-06-03 / 2026-08-07 (active) |
| Stars / forks / issues | 0 / 0 / issues disabled |
| Position vs upstream | **33 commits ahead, 0 behind** `AlexandreRouma/SDRPlusPlus:master` |
| Delta size | 25 files, ~2.3k added lines — of which ~1.9k are one new module |
| Branches | `master` (current), `main` (stale, older snapshot), `atv_decoder_fix` / `audio_sink_fix` (merged topic branches) |

A personal, tightly-scoped fork built around one piece of custom hardware
(an ESP32 antenna switcher), plus the handful of core fixes the author hit
while building it. It is kept religiously rebased on upstream — 0 behind — and
the commit messages are unusually thorough (explain-the-bug style, evidently
AI-assisted, like [LDighera](ldighera.md)). No releases, no docs, no README
changes. Not a "distribution" fork; a working tree that happens to be public.

The whole delta, by group:

| Group | Lines | Verdict |
|---|---|---|
| `antenna_switcher` module (new) | ~1,914 | **Skip** — bespoke hardware |
| `audio_sink` UTF-8 device-name sanitization | +65 | Done here, in RtAudio instead |
| `atv_decoder` teardown ordering | +4/−3 | Done here |
| GUI z-order / floating-window input leaks | +36/−18 | Done here except 2 small gaps |
| CI + docker build plumbing | ~370 | Mostly module wiring; one CI note worth reading |

## Done here

- **Non-UTF-8 audio device names.** Fixed at the source, RtAudio's macOS
  `CFStringGetCString` encoding (`deps/+rtaudio` patch), rather than with
  their sink-level `sanitizeUTF8()`.
- **`atv_decoder` teardown order.** `disable()` stops the DSP blocks before
  deleting the VFO.
- **Floating-window input leaks.** The waterfall, frequency selector and menu
  splitter already gate their mouse handling on window hover.

## Still open: two input-leak gaps

1. **`core/src/gui/widgets/menu.cpp`:** the module-reorder click tests only
   `IsMouseHoveringRect`. Add
   `&& ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows)`; otherwise a
   mouse-down on a floating window over a collapsed menu header (for example
   `websdr_view`) starts a module drag.
2. **`core/src/gui/main_window.cpp`:** set `lockWaterfallControls` while the
   menu splitter is being dragged. The splitter is drawn into the Main window,
   so dragging it across the spectrum keeps Main hovered and the waterfall
   paints VFO hover highlights behind the drag line.

## Skip — the `antenna_switcher` module

~1,900 lines, and the reason the fork exists. A `misc_modules/antenna_switcher`
plugin that drives the author's own ESP32 antenna switcher over the **ESPHome
native API**, pulling `aurimasniekis/cpp-antenna-switcher-client` via CMake
`FetchContent` (pinned tarball + SHA256; as of v0.6.0 it drags in only
header-only asio, having shed protobuf/abseil/libsodium along the way — most of
the fork's build churn is the archaeology of that dependency diet).

Feature-wise it is genuinely well-built: a connection abstraction with a
server-less mock for UI work, a background connect/retry worker, per-channel
tabs with Status / Manual / Auto / Plan sections, a runtime capability handshake
so one client drives differently-shaped boards, and an interactive compass
widget with a bearing needle and cardinal ring driven by an on-board
magnetometer.

But it targets **one person's hardware**, behind a `FetchContent` dependency on
**one person's library**, and it is off by default (`OPT_BUILD_ANTENNA_SWITCHER=OFF`).
Nothing in it generalizes to a rotator or switcher anyone else owns. Not our
problem to carry.

The one transferable *idea* is the **compass widget** — a click/shift-click
interactive dial with a rotating cardinal ring, scaling into a pop-out floating
window. If we ever do rotator control, it's a decent reference for the ImGui
drawing. Look at it then; don't port it now.

## CI notes — read, don't copy

Most of the CI/docker delta is just wiring `-DOPT_BUILD_ANTENNA_SWITCHER=ON
-DOPT_BUILD_ATV_DECODER=ON` into every build script, plus installing CMake ≥ 3.25
on bullseye/focal/jammy for the module's dependencies. All of that is theirs, not
ours.

Two bits are worth knowing about:

- **`cmake -T v142` pinned in the Windows CI.** Their comment says the default
  v143 STL "miscompiles the global `std::mutex` and crashes on Win11 at startup."
  That diagnosis is off — the actual mechanism is the VS 2022 17.10 `std::mutex`
  constexpr-constructor ABI change, which crashes when a binary built with the
  new STL is loaded against an **older `msvcp140.dll`**. Note the history: they
  first tried `_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR`, then dropped it in favour
  of pinning the toolset. Worth filing away — if our Windows packaging ever ships
  a stale redist next to a freshly-built plugin, this is the crash we'll see, and
  the real fix is redist consistency, not a toolset pin.
- **`.github/workflows/build_one.yml`** (+304) — a `workflow_dispatch` workflow
  that builds a single chosen target instead of the full matrix. Genuinely handy
  for iterating on one platform's CI without burning the whole matrix. Small,
  self-contained, no coupling to their module. Consider it if our CI turnaround
  starts to hurt.
- Also of note, `build: rename libcorrect check target to avoid abseil collision`
  — libcorrect's generic `check` custom target collides with abseil's. Only bites
  if we ever pull abseil in. Filed for the day we do.

## Bottom line

Take the two one-line gaps above. Everything else is done or skipped: the
module is bespoke hardware and the CI is theirs.
