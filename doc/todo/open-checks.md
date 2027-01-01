# Open live checks

Date: 2026-12-30. Status: current.

Changes that are finished in the code and pass the tests, but whose behaviour
has not been seen on the device, server or system they are for. This is the only
list of them.

- A change that needs such a check adds an entry here in the same commit.
- An entry is removed when the behaviour was seen; the commit that removes it
  says what was seen, where and when. A failed check becomes a bug.
- Before adding or doing one, look whether normal use has already shown it.
- Unbuilt features do not belong here; they have their own file in `doc/todo/`.

The entries come from commit messages since 2026-11-15 that say something was
not tried. No later commit records the check; ordinary use may have covered it.

## Android device

- [ ] **Crash fixes for a lost window, touch event or USB device** (`4da1a5ab`).
  Unplug a receiver while it plays, and switch apps while touching the screen:
  no crash.
- [ ] **EGL surface retries** (`0c9eb138`, `a3b4e016`). Start the app, lock and
  unlock, switch apps repeatedly: the picture returns each time.
- [ ] **Activity kept across configuration changes** (`6fcf9265`, `6288439c`).
  Split screen, folding, dark mode and display size while playing: the audio goes
  on and the scale is right.
- [ ] **Playback restarted on resume** (`backend.cpp`). Playing, with "Restart Radio
  on Resume" on: switch apps and return, then the same after the activity was
  destroyed ("Don't keep activities"): playback goes on both times. Stopped
  before switching: it stays stopped.
- [ ] **System proxy** (`117f4b7a`). With a Wi-Fi proxy set, a networked source
  connects through it.
- [ ] **Dear ImGui 1.91.9b** (`24ebbe5b`). Menus, text input and gestures work.
- [ ] **Receiver page in the web browser** (`0327034c`). It opens; also to be
  seen on Linux and macOS.

## Receiver hardware

- [ ] **Hermes Lite 2: missing, mute or lost device** (`d0e86892`). Play, then
  disconnect the network cable: playback ends with a reason after about 5 s.
- [ ] **Hermes endpoint** (`hermes.cpp`). A Hermes Lite 2, and an older Hermes or
  Metis board if there is one, play as before: only packets of endpoint 6 count
  as IQ.
- [ ] **USRP or SoapySDR device that is gone** (`playback_session.cpp`). Select the
  source, unplug the device, press Play: the notice shows the driver's message and
  the application goes on. See [the open defect](../bugs/source-start-exceptions.md).
- [ ] **Spectran V6 over HTTP** (`19dbda7b`). Play confirms IQ although the chunk
  centre is compared to the exact Hz.
- [ ] **Dragonlabs, Harogic, KCSDR, SDDC** (`e3f2eea5`, `df9b46cb`). The modules
  compile where their SDK is present, and the source leaves the menu when the
  module is removed.

## Live servers

One receiver at a time, with pauses.

- [ ] **UberSDR `pcm_v4` decoder** (`bfb47985`). Compare with upstream's
  conformance fixtures; this part needs no server.
- [ ] **SpyServer VFO+FFT mode** (`6dcd8737`). Audio, server waterfall and gain.
- [ ] **OpenWebRX+ source in the GUI** (`bbb514ae`). Profile change, waterfall,
  audio; measure the extra latency of the IQ path.
- [ ] **KiwiSDR server waterfall and IQ window in the GUI** (`194689e0`).
- [ ] **Remote receiver browser** (`a5ee957f`). Probe and Connect for each source
  type.
- [ ] **Clean stop and restart of network sources** (`b5dcbf61`, `7913458d`,
  `d9273405`). Stop, deselect and Play again: no old audio, no frozen window.
- [ ] **CONNECT tunnel for SpyServer and SDRIAK server** (`a5e0bf27`). Connect
  through a real HTTP proxy.
- [ ] **Proxy mode "system" on Windows** (`f5c595ec`). On a network with a real
  PAC script or WPAD server.
- [ ] **Network source against a real sender** (`a4f739e7`). TCP and UDP; stop
  the sender: TCP reports the lost connection.

## Desktop application

- [ ] **Play state in the core** (`playback_session.h`). In the window: Play and
  Stop with a local source and with RTL-TCP, the "Starting..." and failure
  notices, Play disabled without a file in File source, `--autostart`, changing
  the source while playing. With SDRIAK Server: Play disabled until connected,
  Play and Stop, the server stopped while playing. With OpenWebRX+ and
  UberSDR: Play, Stop and the remote browser's Connect. Without a module test:
  Play and Stop with KiwiSDR, QMX Server, RFspace, SpyServer, Spectran (HTTP),
  Airspy HF+ and MiriSDR; Airspy HF+ unplugged while playing; `\start` and
  `\stop` over rigctl. On Android: playback resumes after suspend.
- [ ] **Work without a frame** (`ui_timer.h`). Window minimized: WebSDR View
  releases its KiwiSDR receivers when the reception time is over (one local
  receiver), the rigctl client reconnects after the rig's server restarts, the
  scanner goes on and Discord shows a changed frequency. On Android the first
  three with the screen dark. Leaving the app there releases the WebSDR
  receivers at once, and returning reconnects a rig lost meanwhile, also after
  the activity was destroyed ("Don't keep activities").
  The scanner also goes on with a server waterfall (SpyServer or a local
  KiwiSDR), window minimized and on Android with the screen dark.
- [ ] **Tuning model** (`tuning_model.h`). Dragging the frequency scale and the
  zoomed spectrum past its edge, the wheel and arrow keys move scale, spectrum,
  band plan and source together. With two VFOs, a click and Page Up/Down select
  one, and the frequency display follows. Dragging a VFO and its edges, in USB,
  LSB and AM, moves the reception and the bandwidth in the radio menu with it.
  With a QMX, turning its knob, dragging the scale and changing the mode keep
  radio and display together.
  Recalling a bookmark without a VFO tunes the source once. On an OpenWebRX server,
  changing the profile moves the display to the new band.
  VFOs keep their colours after a restart, and the frequency display stops at
  the limits of a source that has them, such as an RTL-SDR. With File source and
  with an OpenWebRX server's waterfall, dragging the frequency scale past the
  edge does not move the centre; with another source it does.
- [ ] **Sinks menu, volume and FFT size** (`volume_slider.cpp`, `tuning_display.cpp`).
  The volume slider and mute button look and work as before in the top bar and in
  the Sinks menu, and a selected audio device is kept after a restart. Changing
  the FFT size clears the waterfall and goes on in the new resolution, also after
  a source with a server waterfall was used.
- [ ] **Dialogs over the spectrum** (`popup_dialog.cpp`). While a bookmark, a
  frequency offset, SDRplay's AGC parameters or an OpenWebRX profile is edited,
  clicks, the wheel and the arrow keys do not tune.
- [ ] **Bookmarks and spots on one label layer** (`spectrum_labels.h`). Shown together
  at the top, they do not cover each other: bookmarks take the first rows. Each display
  setting of the bookmarks works, and a click selects the bookmark in its list. A
  right-click still offers a new bookmark. Spots appear at their
  frequencies, follow panning and zooming, keep clear of the band plan at the top
  and are cut off at the edges of the FFT. A click tunes the selected VFO once and
  marks the spot; the tooltip shows it. Dragging the spectrum or a VFO across a
  spot goes on, also when it is released on the spot or over the menu: the next click
  or tap beside it tunes. On Android, a tap on a spot tunes.
- [ ] **DAB start and reconfiguration** (`c90e8e9e`, `da82c60a`). Enable DAB and
  play an ensemble; replay the Bayern recording across its reconfiguration.
- [ ] **Audio NR2** (`54d988f0`). Switch it on during long playback: the delay
  does not grow. Speech sounds as clear as before at low volume, and the level
  beside the switch follows the audio (`af_nr.h`).
- [ ] **rigctl server** (`d6e199bc`). A logging program reads and sets frequency
  and mode while the GUI is in use.
- [ ] **Configuration from 1.4.0-rc** (`3657e4b4`). Started on such a
  configuration, the new network sources and MiriSDR appear in the source menu.
