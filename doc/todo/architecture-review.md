# Architecture review: shortcomings, and what to take from other programs

- **Date** 2026-12-27
- **Status** current: proposed. Of stage 3, the tuning model and a test of the
  receive path exist (§3.6, §3.10); nothing else is implemented
- **Scope** The way from the driver to the loudspeaker, waterfall, file and
  network client, and everything that controls it. Panels, themes and band data
  are left out.
- **Basis** This repository's code and design documents, and
  [dsp-pipelines.md](../research/dsp-pipelines.md), which compares 50 other
  projects. Section numbers of that report are written as "report §4.8".
- **Related plans** The sample path is worked out in
  [dsp-pipeline-redesign.md](dsp-pipeline-redesign.md) ("the redesign"). Control
  and presentation are worked out in
  [ui-control-and-presentation.md](ui-control-and-presentation.md) ("the UI
  plan"), threads and jobs in [threading-review.md](threading-review.md). This
  document joins them, adds what they leave out, and gives one order of work.

## 1. Summary

The two ends of the program are sound. Radios, decoders and audio outputs are
plugins, and every decoder gets its samples at the rate it asked for, whatever
the radio delivers. The middle is the problem: samples travel without saying
what they are, everything between the driver and the sound card runs in one
serial chain, and the spectrum and the signal level exist only in the waterfall
widget.

| # | Shortcoming | What the user notices | Section | Priority |
|---|---|---|---|---|
| 1 | Samples do not carry rate, frequency or position | Bursts of wrongly tuned signal after a retune or rate change; recordings with a wrong rate | §3.1 | High |
| 2 | Losses are not reported, though many drivers report them | Clicks and decoder failures without an explanation | §3.2 | High |
| 3 | One slow consumer holds up all others | A slow disk or a busy window causes audio gaps | §3.3 | High |
| 4 | Delay grows after a stall and stays; two clocks are never matched | Audio lags behind the waterfall more and more; a dropout about every 13 minutes in the worst case (calculated) | §3.4 | High |
| 5 | A change stops and restarts threads | Gaps when switching mode; code that is hard to change safely | §3.5 | Medium |
| 6 | Spectrum and signal level belong to the GUI | Signal level and scanner depend on the waterfall | §3.6 | Medium, but it blocks 7 and 10 |
| 7 | The server sends the whole input to one client | Remote use needs a fast link and is limited to one person | §3.7 | A product decision |
| 8 | Every source and sink repeats the same plumbing | A lost device leaves the program "playing" in silence; fixes reach one source at a time | §3.8 | Medium |
| 9 | Modules talk through untyped calls, and are not taken down at exit | Crashes when versions or lifetimes do not match | §3.9 | Low to medium |
| 10 | The receive path can be neither tested nor observed as a whole | Faults like 1 to 4 stay unnoticed for a long time | §3.10 | High, and cheap in part |

**The proposal in four sentences.** Give every packet a small header and every
consumer its own bounded queue. Run each receiver on one thread, as a list of
plain calls that can be exchanged between two packets. Move the spectrum and
the signal level out of the waterfall into the core, so that a receiver is
complete without a window. Then the server can offer receivers to its
clients, not only raw samples.

**If only a little gets done**, do stages 1 and 2 of §5. They remove
shortcomings 1 and 3, make every loss and delay visible, and prepare the rest.

## 2. What to keep

- **Decoders behind a fixed rate.** 13 modules call `createVFO()` with their own
  rate and bandwidth. Only the VFO has to react when the input changes. WDSP
  and OpenWebRX are built the same way (report §4.11, §4.16).
- **Kernels separate from threads.** At least 39 of 62 files with a threaded
  block also have a plain `process(count, in, out)`. A receiver on one thread
  can be assembled from them.
- **Bounds that are stated and checked.** `RxVFOKernel::maxInputChunk()` and
  `RationalResampler::maxOutputBlock()` already answer the question that every
  stage should answer.
- **A checked plugin interface.** `ModuleManager::ABI` is compared when a module
  is loaded, so a changed interface is refused with a message.
- **One place for posts to the UI thread**, with stated rules
  ([threading.md](../design/threading.md)).
- **Server spectra that state their own position.** `SpectrumFrame` has a start
  frequency, a span and a display time. Local spectra do not have this yet.

## 3. Shortcomings

### 3.1 Samples have no identity

`dsp::stream` passes a count. Everything else is told separately, at another
time. Because that is not enough, the same need has been met four times with
four special mechanisms:

| Mechanism | Where | What it carries | Limit |
|---|---|---|---|
| Rate revision in front of each compressed block | [server.cpp](../../core/src/server.cpp) | Which rate a block belongs to | Server only; the client learns the rate, not the centre |
| Markers at a sample position | [prebuffer.h](../../core/src/dsp/buffer/prebuffer.h), used by KiwiSDR, SpyServer, UberSDR, OpenWebRX | When a retune arrives | Ends at the prebuffer; the ring and streams behind it add an unknown delay (measured, report §2.4) |
| Window offset and mute with a session number | [vfo_manager.cpp](../../core/src/signal_path/vfo_manager.cpp), twelve functions | Which centre the samples have | One set for all VFOs, a second for a single VFO |
| `setInputSampleRate(rate, true)` | SDRIAK server source | Nothing; it discards what is queued | Leaves a gap |

A fifth and sixth are half-built: the baseband noise reduction asks the front
end for its rate with every packet, and resets itself on `onRetune`. Both take
effect at the time of the command, not of the sample
([if_nr.h](../../misc_modules/noise_reduction_logmmse/src/if_nr.h)). The rate is
a plain `double` written by the UI thread, so the read is also unsynchronised.

*Others.* CubicSDR, UberSDR, FFmpeg and dump1090 write the facts into the packet.
UberSDR's comment names the reason: by the time a packet is read, the setting
may have changed, and the header would lie (report §4.4, §4.10, §4.16, §4.17).

*Here.* The packet header of the redesign §2.1. It replaces all four mechanisms
and the two half-built ones.

### 3.2 Losses are invisible

- The input ring loses 32 packets when it laps, and says nothing.
- Eight sources receive a loss report, a sample number or a change flag from the
  driver and drop it. The table is in report §4.13. SDRplay is the clearest
  case: its library marks the callback in which the new frequency begins and
  numbers every sample, and we ignore both.
- Hermes, RFspace and SpyServer packets have sequence numbers that nobody
  checks for gaps. KiwiSDR does check, and shows the count in its menu.
- The Audio sink fills gaps with silence without counting them. Only the
  Android sink shows a count of device underruns.

A user who hears clicks cannot tell whether the USB bus, the CPU, the network or
the sound card is at fault. Neither can we, from a bug report.

*Others.* ka9q-radio numbers its blocks and repairs time and phase after a gap.
dump1090 has a flag and a count in each buffer. NovaSDR counts drops per client
and per stream (report §4.8, §4.10, §4.16).

*Here.* First count and show (stage 1). Then pass the loss on as a jump in the
sample position (redesign §2.1).

### 3.3 One slow consumer holds up all others

The [splitter](../../core/src/dsp/routing/splitter.h) copies each packet to one
output after the other and waits for each. Behind it, in series with the audio:

- **the spectrum**, whose thread takes the waterfall's lock, then does zoom,
  smoothing and level measurement in `WaterFall::pushFFT()`;
- **the baseband recorder**, which writes to disk on its DSP thread;
- **every other VFO**, each with its own decoder.

*Others.* OnAir SDR and sdrtrunk give each consumer a bounded queue, and all the
web receivers limit what may wait for one client. The rule for a full queue
follows from the content: skip for a spectrum, one clean gap for audio, wait
when reading a file. NovaSDR's limits show the idea: 128 packets of audio, 8 of
waterfall.

*Here.* Redesign §2.2. Two additions from this review:

- **The rule belongs to the consumer, the wait belongs to the source.** A source
  that can wait, such as a file, declares itself lossless, as in sdrtrunk. The
  file source then no longer needs to switch the front end's buffer off.
- **Disk writes get their own thread and queue**, with the loss noted in the
  recording's log.

### 3.4 Delay grows, and nobody sees it

After any stall the backlog stays, because the sound card sets the pace
([dsp-pipeline.md](../design/dsp-pipeline.md) §6.4). The clocks of radio and
sound card also differ. That document calculates about 13 minutes from an empty
ring to a lap for an RTL-SDR in the worst case of ±50 ppm on each side.

The total delay cannot be read out; only the Android sink shows its own part. No
stage states its delay: the DSP code has no function for it.

*Others.* sdroxide cuts a standing backlog back in one step. Linrad shows the
delay from antenna to loudspeaker part by part. JUCE, GStreamer and PipeWire add
up what each stage reports. libsamplerate, soxr and libswresample change their
ratio smoothly while running, which is how a player follows the sound card's
clock (report §4.1, §4.12, §4.14, §4.15, §4.17).

*Here*, in three steps that each help alone:

1. Show the fill of every queue and the sum of the delays.
2. Cut a standing backlog (redesign §2.7). It repairs stalls.
3. Match the clocks (§4.4 below). It removes the periodic dropout.

### 3.5 A change stops and restarts threads

- `TempStop` is used in 72 places. Each joins a thread and starts it again.
- `RadioModule::selectDemod()`
  ([radio_module.h](../../decoder_modules/radio/src/radio_module.h)) does five
  jobs in one function of about 110 lines: it parks the audio, replaces the
  demodulator, reads and repairs the configuration, sets the VFO and its display,
  and calls the setters of every filter. The order matters and is not written
  down.
- `IQFrontEnd::setDecimation()` sets the rate twice, so every VFO and the
  spectrum are rebuilt twice. A TODO in the code says so.

*Others.* sdroxide, SDRangel and ka9q-radio apply commands on the receiver's own
thread, between two blocks. JUCE builds the new plan beside the old one and
swaps a pointer. OpenWebRX replaces one stage and leaves the others running.
NovaSDR copies all settings once per frame, so a frame never sees half of a
change.

*Here.* Redesign §2.4 for the chain, plus §4.3 below for the settings.

### 3.6 Spectrum and signal level belong to the GUI

Tuning does not: `sigpath::tuningModel` holds the centre, the span and the VFOs,
the waterfall draws them, and `core/src/signal_path` includes no GUI header.
`scripts/check_architecture.py` keeps it that way. What remains:

- Seven files outside the GUI folder use `gui::waterfall`, among them the
  scanner, the frequency manager and `core.cpp`.
- A VFO's offset is relative to the centre, and the waterfall moves VFOs when
  the span shrinks, without restoring them when it grows again.
- Signal level and SNR are calculated inside the waterfall widget, for the
  selected VFO and the one under the mouse.
- The scanner takes its spectrum from the waterfall and decides with a clock
  when the tuner has settled. A spectrum that states its centre frequency and
  sample position would answer that exactly.
- The WFM demodulator includes a GUI header and draws RDS text on the waterfall.

So a receiver runs without a window, but has no spectrum, level or scanner.
[state-ownership-bypass.md](../bugs/state-ownership-bypass.md) describes the
faults that follow from several copies of the same setting.

*Others.* All the web receivers and ka9q-radio run receivers without any
display. sdroxide keeps its engine in a library of its own.

*Here.* §4.2 below, and the absolute frequency of §4.1.

### 3.7 The server sends the whole input to one client

The server passes on the radio's full stream. A second client is refused while
one is streaming. `PACKET_TYPE_VFO` and `PACKET_TYPE_FFT` exist in
[server_protocol.h](../../core/src/server_protocol.h) but nothing uses them. The
packet header has a type and a size; loss, position and centre frequency are not
transmitted.

What a client needs for one signal, compared with what it gets (calculated,
without compression):

| Stream | Data rate |
|---|---|
| Whole input, 2.4 MS/s, 8-bit I and Q | 4 800 kB/s |
| One wide FM channel, 250 kS/s, 16-bit I and Q | 1 000 kB/s |
| One channel for voice or data, 48 kS/s, 16-bit I and Q | 192 kB/s |
| Mono audio, 48 kS/s, 16-bit | 96 kB/s |
| Spectrum, 2 048 points, 20 rows/s, 8-bit | 41 kB/s |

*Others.* Every web receiver sends each listener a channel and a spectrum, and
limits what may wait for that listener. With many listeners, PhantomSDR-Plus,
NovaSDR and ka9q-radio share one forward FFT among all channels.

*Here.* §4.6. It needs §3.6 solved first. Whether we want it is a product
decision (§7).

### 3.8 Every source and sink repeats the same plumbing

34 source modules hold about 20 200 lines in their main files. Most contain their own
receive loop or callback, sample conversion, collection into blocks, block size
rule and shutdown order. The six sinks do the same with packers and callbacks.
Consequences:

- **A lost device goes unnoticed.** 19 of the 34 sources have no code that
  reports a failed stream to the application; one of them, QMX, shows the error
  in its own menu. In bladeRF, LimeSDR and USRP the receive loop ends on an
  error and Play stays on (read from the code, not reproduced).
- **Improvements do not spread.** The common play request with a time-out for the
  first samples (`sources::PlaybackRequest`) exists, but only seven sources use
  it.
- **Conversions differ.** SDRplay converts sample by sample; others use VOLK.

*Others.* SoapySDR has one table of converters, by source and target format, and
one form for the result: count, flags, time. sdroxide reopens a lost source on a
worker thread, with growing pauses, and hands it over when it is ready.
OpenWebRX+ retries ten times at 15 s intervals.

*Here.* §4.5.

### 3.9 Untyped calls between modules, and no teardown

- Modules call each other through `callInterface(name, code, void*, void*)`.
  Three modules register such an interface: Radio, Recorder and the Meteor
  demodulator. The compiler checks neither the code nor the types.
- Noise reduction is inserted into the radio as a raw `Processor*`; its sample
  rate is told separately.
- Module instances are not deleted at exit, because six sources do not
  unregister themselves
  ([desktop-module-teardown.md](../bugs/desktop-module-teardown.md)). Destructors
  therefore are never exercised.

*Here.* A small abstract class per service (`RadioControl`, `RecorderControl`),
found by type and name, protected by the existing ABI number. Registrations
become objects that unregister when they are destroyed. The teardown follows the
order given in the bug report.

### 3.10 No test and no view of the whole path

The tests in `core/tests` cover single classes well: restart of blocks, stream
capacity, the resampler, the IQ window. `receive_path_tests` runs IQ through the
front end into two receivers made by the VFO manager. None goes on to an audio
output, and none has a backlog, a loss or a late marker. The faults of §3.1 to
§3.4 lie there.

While running, there is no page that shows threads, queues, rates or losses. The
debug menu shows the UI queue, and only in builds with `SDRPP_ENABLE_DEBUG_MENU`.
[dsp-pipeline.md](../design/dsp-pipeline.md) §9 lists six measurements worth
adding.

*Others.* OnAir SDR requires bit-identical output for any number of threads.
OpenWebRX+ prints its tree of stages. FFmpeg logs why a graph was rebuilt.

*Here.* §4.7.

## 4. Target

```
 source ─► IqWriter ─► packets with header ─┬─► receiver 1 ─► audio, decoder
 (driver       │                            ├─► receiver 2 ─► server client
  code only)   │ loss, time, format         ├─► spectrum ───► waterfall, level, scanner
               ▼                            └─► recorder ───► file
          signal-path status
                                    core, no GUI
 ───────────────────────────────────────────────────────────────────────
 tuning model · receiver settings · play state   ◄── commands from the GUI, rigctl,
        │                                            scanner, remote client
        └─► snapshots ─► waterfall, panels
```

### 4.1 Who owns what

| State | Kept today in | Proposed owner | Others see |
|---|---|---|---|
| Rate and centre of the samples | Front end, source menu, waterfall | The packet | The header |
| Wanted frequency and bandwidth of a VFO | Tuning model in the core, as an offset | The same, absolute | Snapshot; the waterfall draws it and sends commands |
| Radio settings | 26 fields in `RadioModule`, copied to the filters by setters | One settings value per receiver | Snapshot |
| Spectrum, level, SNR | Waterfall widget | Spectrum service in the core | Frames with a header |
| Play, starting, failed | `sources::PlaybackSession` in the core, and `running` in every source | The session alone | Snapshot |

The rule is the one of the UI plan: one owner, commands in, snapshots out. The
wanted frequency is **absolute**. An offset from the centre changes its meaning
with every retune; an absolute frequency does not.

### 4.2 Spectrum service

One thread takes packets, calculates the FFT and publishes `SpectrumFrame` with
start frequency, span and sample position, for local and server spectra alike.
Waterfall, level meter, scanner and server clients are its readers. Zoom, colour
and smoothing stay in the widget. Level and SNR are calculated per receiver from
the frame, so they exist for every VFO and without a window.

The scanner then waits for the first frame whose centre is the new frequency and
which is not marked as settling. Its tuning-time setting becomes a fallback for
hardware that says nothing.

### 4.3 Settings as one value

```cpp
struct RadioSettings {            // a plain value, built by the control thread
    DemodID mode;
    double bandwidth;             // Hz
    float squelchLevel;           // dB
    bool noiseBlanker;
    // ...
};
```

Choosing a mode then takes three separate steps:

1. **Load** the settings of that mode from the configuration. No DSP involved.
2. **Build** the stages the settings ask for, on the control thread. A stage that
   is off is not built. RDS exists only when it is switched on.
3. **Publish** settings and stages together. The receiver takes them between two
   packets.

This cuts `selectDemod()` along its natural seams, and each part can be tested
alone. It also makes the memory of unused filters go away: in CW, 145.5 MB of
the radio's 196 MB belong to blocks the mode does not allow (calculated,
[dsp-pipeline.md](../design/dsp-pipeline.md) §3.1).

### 4.4 Matching the clocks

For live sources, the receiver's last resampler gets a ratio that may move
slightly. A slow controller keeps the audio queue at its target fill:

- measure the average fill over several seconds;
- change the ratio in very small steps, within a limit that covers the tolerance
  of both clocks;
- leave the ratio alone for a file, which can wait.

The resampling itself is not new here: the symbol clock recovery
([mm.h](../../core/src/dsp/clock_recovery/mm.h)) already interpolates in a
polyphase bank with a moving step. Controller speed and limits need listening
tests, above all with CW and digital modes, where a changing ratio shifts the
pitch. This comes after the backlog cut, which solves the larger part of the
problem.

### 4.5 A common base for sources

A source should contain driver code and nothing else.

| Task | Today | Proposed |
|---|---|---|
| Convert samples | Each source | One table of converters by format, after SoapySDR |
| Collect into packets | Each source | `IqWriter` (redesign §2.6) |
| Say what is known | Nowhere | A declaration: can wait or not, expected retune delay, can change rate while playing |
| Report loss and changes | A few show a count or a warning; none passes it on | `reportLost()`, `setFormat()`, `restart()` |
| Report a failed stream | 13 of 34 sources | One call `failed(reason)`; the session stops Play and shows the reason |
| Reconnect | Some network sources | In the session, with growing pauses, off the UI thread |
| Register | Raw pointers, undone by hand | An object that unregisters itself |

Sinks get the mirror image: a reader that fills the device's buffer, counts
silence, reports its delay and drives §4.4.

### 4.6 Server with receivers

The present mode, the full stream for one client, stays. In addition a client can
ask for one or more receivers and a spectrum:

- **The receiver is the same object as in the desktop program.** The server
  streams IQ after the VFO, so all decoding and noise reduction stay in the
  client. That is close to what our KiwiSDR and UberSDR sources receive today,
  and the per-VFO routing for UberSDR fits it.
- **Each client has its own queues** and drop counters. A slow client loses its
  own packets.
- **Each packet carries the header** of §3.1 over the network.
- **Who may tune the radio** must be decided: the first client only, or everyone
  within a fixed input range, as the web receivers do.
- **One FFT for all channels** pays only with many listeners. Measure one VFO's
  cost before deciding.

New packet types need a version check, so that old clients and servers go on
working together.

### 4.7 Seeing and testing the path

**A page "Signal path"**, with a button that copies it as text. It has to be in
every build, not only in those with the debug menu, because bug reports are its
purpose:

- for each source: rate, packet size, losses reported by the driver;
- for each queue: fill in milliseconds, highest fill, packets dropped;
- for each receiver: stages with rate and delay, time spent per packet;
- for the output: device period, underruns, total delay.

**One test program for the whole path.** A synthetic source sends a carrier with
known gaps, retunes and rate changes through front end, receiver and a
collecting sink. It checks frequency, timing and count of the output.
`receive_path_tests` is its beginning.

**A comparison test** for the move to one thread: the same input through old and
new chain must give the same samples.

## 5. Order of work

Each stage can be released by itself. "Size" compares the stages with each other;
it is an estimate from the number of files touched, not of time.

| Stage | Contents | Removes | Needs | Size |
|---|---|---|---|---|
| 1. See it | Counters in ring, sources and sinks; "Signal path" page; small defects of redesign §4 | Half of 2 and 10 | – | Small |
| 2. Carry it | Packet header, queue per consumer, VFO follows the header (redesign steps 0–2) | 1, 3, most of 2 | – | Medium |
| 3. Free it from the GUI | Spectrum service, absolute VFO frequencies, WFM without GUI headers, test up to the audio output (tuning model: done) | 6, 10 | Better after 2 | Large |
| 4. One thread per receiver | Settings as one value, stages built beside and swapped (redesign step 3), backlog cut | 5, most of 4 | 2 | Large |
| 5. Common base for sources and sinks | §4.5; recorder and sources moved one by one (redesign steps 4–6); teardown | 8, rest of 2, half of 9 | 2 | Medium, spread out |
| 6. Match the clocks | §4.4 | 4 | 4, 5 (sinks) | Small to medium |
| 7. Server with receivers | §4.6 | 7 | 3, 4 | Large |

Stages 3 and 4 are independent of each other after stage 2. I recommend 3 first:
its test of the whole path then protects the larger rewrite in 4. Typed module
interfaces (§3.9) can be added whenever one of the three modules is changed.

**Why stage 1 comes first.** It is small and changes no structure. It also
replaces assumptions by numbers: how often users lose samples, where, and how
large the delay is. If the losses turn out to come mainly from USB, stage 5
becomes more urgent than stage 4.

## 6. What not to take

- **A general flow graph** (GNU Radio, PothosCore). It would replace the plugin
  interface and solves problems we do not have.
- **Tags as key and value.** See redesign §5.
- **A new DSP library** for its kernels. Ours exist, are tested and use VOLK.
  What we lack is how liquid-dsp, r8brain and KFR declare size and delay.
- **Disconnecting a slow client**, as OpenWebRX does. Dropping its packets and
  counting them is kinder and just as safe.
- **One process per stage or per client.** It does not fit Android.
- **One engine file for everything.** sdroxide shows both sides: a single thread
  that is easy to reason about, and one file of about 25 000 lines.
- **Several radios at once.** The front end is a global object today. Nothing
  above makes it harder to change that, but nobody has asked for it.

## 7. Open decisions

1. **Server direction (§4.6).** Offer receivers to several clients, or stay with
   the full stream for one? It decides whether stage 7 exists and how early
   stage 3 pays off. Recommendation: decide after stage 3; only the header in the
   network packet should be settled earlier, with stage 2.
2. **Order of stages 3 and 4.** Recommended: 3 first.
3. The three decisions in redesign §7: queue length, played or discarded samples
   after a retune, and the scope of the first receiver thread.

## 8. How sure this is

- **Measured** (report §2.4): wrong tuning after a stall, late markers, silent
  loss in the ring, cost of a thread per stage, cost of a chain swap. One
  Windows machine; the new design as a prototype only.
- **Read from the code, not reproduced**: ignored driver reports, sources that
  end silently, recordings with an old rate, unsynchronised reads.
- **Calculated**: data rates in §3.7 and memory figures.
- **Not examined**: behaviour on Android and Linux, the decoders' own algorithms,
  the network protocols of third parties beyond our notes, and the CPU cost of
  several VFOs at high input rates.
