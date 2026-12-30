# DSP pipelines of other radio programs, compared with ours

- **Date** 2026-12-27
- **Method** Source code read at the commits in §7; nothing here comes from
  feature lists. Measurements were made on one machine against the classes in
  this tree, see §2.4. Statements about threads and buffers in SDRIAK rely on
  [dsp-pipeline.md](../design/dsp-pipeline.md) and
  [buffer-size-requirements.md](../design/buffer-size-requirements.md).
- **Follow-up** What this means for SDRIAK as a whole is in
  [architecture-review.md](../todo/architecture-review.md); the design of the
  sample path is in [dsp-pipeline-redesign.md](../todo/dsp-pipeline-redesign.md).

## 1. The answer in short

All three suspected problems are real. Other programs solve each of them, but
none solves all three.

| Problem | Verdict for SDRIAK | Best answer found | Where |
|---|---|---|---|
| Implicit buffer sizes | Confirmed. One constant (1 000 000 samples) serves every edge, and the safe bounds are derived by hand | Size each buffer from the sample rate and a duration; let each stage declare what it needs | GNU Radio 4, SDRangel, OnAir SDR, sdrtrunk |
| Hard to rebuild | Confirmed. The objects are cheap to build (0.24 ms for a WFM VFO, measured); stopping threads and relinking pointers is the hard part | Build the new chain on another thread, then swap one pointer between two blocks | JUCE; sdroxide and SDRangel rebuild between blocks without stopping a thread |
| No reaction to rate, tuning or loss | Confirmed. A stream carries a sample count and nothing else | Put rate and centre frequency in every packet; the consumer compares and adapts | CubicSDR and UberSDR; ka9q-radio for loss; sdroxide for tuning delay |

Five findings shape the design:

1. **Annotation has to travel with the samples.** SDRangel sends rate and
   frequency changes through message queues, and they overtake samples still
   waiting in the FIFOs. We have the same fault: after a 100 ms stall, our
   current classes process about 100 ms of signal with the wrong tuning
   (measured, §2.4). With the values in the packet header the figure is 0 ms.
   UberSDR writes rate and channel count into each packet for the same reason.
2. **A generic tag system is not needed.** GNU Radio 3 has sample-accurate
   tags, but in its own library only the throttle and the metadata file sink
   act on the rate tag; no filter, resampler or demodulator does. GNU Radio 4
   needs elaborate rules for splitting work at tags. A small fixed
   header, with changes only at packet boundaries, avoids both.
3. **One thread per stage costs more than the DSP.** Ten light stages at
   614 samples per packet use 235–252 µs of CPU per packet as threads, and
   15–17 µs in one thread (measured). sdroxide, OnAir SDR, SDRangel, Quisk and
   WDSP all run a whole receiver chain in one thread.
4. **Most of the parts exist here already.** At least 39 of our 62 files with
   a threaded block also have a plain `process(count, in, out)`.
5. **Drivers tell us more than we use.** Eight of our sources receive a loss
   report, a sample number or a change flag from the driver and drop it
   (§4.13).

## 2. The three problems in our code

### 2.1 Buffer sizes are implicit

- Every `dsp::stream` allocates two buffers of `STREAM_BUFFER_SIZE`
  (1 000 000 samples; 262 144 on 32-bit Android), whether its packets hold
  13 samples or 100 000. A complex stream takes 16 MB.
- Capacity is not part of any block's interface. Blocks that expand their
  input depend on bounds worked out by hand, marked `[RATE-SIZED]` and indexed
  in buffer-size-requirements.md §6.1.
- `swap()` checks the size after the block has written its output
  ([stream.h](../../core/src/dsp/stream.h)). The check turns heap corruption
  into an abort; it does not prevent it.
- The input ring counts packets, not time. Its 32 slots hold 3.2 ms for KCSDR
  at 40 MS/s and 2.1 s for HackRF at 2 MS/s (calculated, input-source.md §3.3).
- When the ring laps, 32 packets disappear and nothing is logged.

### 2.2 The pipeline is hard to rebuild

- Every block owns a thread. Changing a parameter joins that thread and starts
  a new one (`TempStop`, 72 places in the tree).
- Blocks hold pointers to each other's streams. Inserting a stage means
  stopping both neighbours, moving pointers and restarting in the right order.
  `dsp::chain` does this for optional blocks; everything else is by hand.
- `RadioModule::selectDemod()`
  ([radio_module.h](../../decoder_modules/radio/src/radio_module.h)) shows the
  result: it parks the audio chain on a dummy stream, deletes the demodulator,
  rewires two chains and calls about ten setters, each stopping threads.
- The work itself is small: 0.24 ms to build and destroy a WFM VFO, and
  0.83 ms (median) to change a VFO's input rate (measured).

### 2.3 The pipeline cannot react to changes

`dsp::stream` hands over an `int`. The rate, centre frequency, position, time
and any loss are known only outside the stream, so each change needs its own
side channel:

| Event | How it reaches the DSP | What goes wrong |
|---|---|---|
| Sample rate | `core::setInputSampleRate()`, called from 116 places in the source modules | Samples already queued are processed at the new rate, unless the caller asks for all queues to be discarded |
| Centre frequency | `SourceManager::onRetune`, emitted when the command is sent | One subscriber. AGC, DC blocker, squelch, noise profile and waterfall treat queued samples as if they followed the retune |
| Server IQ window moves | Marker callbacks at the network prebuffer, then `commitIQWindowOffset()` and `muteAllFor()` | The VFO sits behind the ring and two streams, so the marker acts too early by the backlog (measured, §2.4) |
| Lost samples | Not reported; eight sources drop what the driver reports (§4.13) | Nothing downstream can tell a gap from signal |
| Audio rate | The OMLSA audio noise reduction is told from its menu's draw code | The rate is followed only while the menu is drawn |
| IF rate | The LogMMSE noise reduction polls the front end for every packet | It learns the new rate at the wrong sample |

Three places have grown their own barrier so that old samples do not meet new
settings: `applyRate()` in the MiriSDR source, the acknowledged rate revision
in the SDRIAK server client, and `IQFrontEnd::setSampleRate(rate, true)`. Each
is correct on its own. That three were needed shows that the stream lacks
something.

Most local sources disable their rate control during playback, as does the
decimation control, so a rate change there is a full restart. A live rate
change comes from a remote SDRIAK server, from a KiwiSDR server's reported
audio rate, or from a MiriSDR tuner switch. The recorder reads the rate once,
in `start()`, so a recording that spans such a change has a wrong rate in its
header from that point on (read from the code, not reproduced).

### 2.4 Measurements

All values in this section are measured. Machine: Intel Core i3-N300,
Windows 11, 1 ms timer period, in light use. "Current classes" are
`dsp::stream`, `SampleFrameBuffer`, `Splitter` and `RxVFO` from this tree.
"Prototype" is a test program that passes packets with a 40-byte header
through one bounded ring to one receiver thread, using the same DSP kernels.

**Cost of a thread per stage.** Each stage multiplies its samples once. Ranges
cover three runs. CPU time is counted in processor cycles and includes the
thread that produces the packets.

| Stages | Packet | Packet rate | CPU, thread per stage | CPU, one thread | Median delay, thread per stage | Median delay, one thread |
|---|---|---|---|---|---|---|
| 1 | 5 888 samples | 408 packets/s | 78–101 µs/packet | 50–51 µs/packet | 50–71 µs | 25–29 µs |
| 10 | 5 888 samples | 408 packets/s | 329–384 µs/packet | 48–64 µs/packet | 421–556 µs | 84–136 µs |
| 10 | 614 samples | 408 packets/s | 235–252 µs/packet | 15–17 µs/packet | 316–348 µs | 26–28 µs |
| 10 | 118 samples | 408 packets/s | 210–266 µs/packet | 14–16 µs/packet | 291–360 µs | 19–21 µs |
| 10 | 4 096 samples | 2 441 packets/s | 233–262 µs/packet | 21–26 µs/packet | 353–562 µs | 125–142 µs |

The cost of a hand-over does not depend on the packet size, so it weighs most
where our packets are smallest: after the VFO.

**Signal processed with the wrong settings.** A carrier at a fixed radio
frequency passes through a real VFO while the source changes. The table gives
the output time during which the measured frequency is off by more than 500 Hz.
Ranges cover three runs.

| Change | Stall just before the change | Current classes | Prototype |
|---|---|---|---|
| Centre frequency +50 kHz | none | 0 ms | 0 ms |
| Centre frequency +50 kHz | 50 ms | 31–51 ms | 0 ms |
| Centre frequency +50 kHz | 100 ms | 96–102 ms | 0 ms |
| Rate 2.4 → 2.048 MS/s | none | 5.1 ms | 0.8 ms |
| Rate 2.4 → 2.048 MS/s | 50 ms | 57–65 ms | 0.8 ms |
| Rate 2.4 → 2.048 MS/s | 100 ms | 113–117 ms | 0.8 ms |

The remaining 0.8 ms is the resampler's filter filling up. The test source
changes at a known sample and keeps its phase; a real tuner adds its own
settling time and a phase jump, which no header removes.

**Markers.** The classes of the KiwiSDR path (250 ms prebuffer, ring, splitter)
at 12 kS/s with 512-sample packets, and a consumer paced like an audio device.

| Earlier consumer stall | The marker acts too early by |
|---|---|
| none | 10 ms |
| 100 ms, once | 100 ms |
| 250 ms, once | 250 ms |

The error stays after the stall ends, because the paced consumer never catches
up (dsp-pipeline.md §6.4).

**Loss.** With the consumer stalled, 40 packets written to the current ring
gave 8 delivered and 32 lost, without a message. In the prototype, 87 040 to
92 160 of 409 600 samples were dropped during a 200 ms stall, and the packet
headers reported exactly that number in all three runs.

**Rebuilding while running.** The prototype replaced its whole VFO chain
280–314 times during 2 000 packets of 2.4 MS/s input and lost none. The
hand-over took the control thread 10 µs (median) and at most 237 µs. Median
packet delay rose from 124–141 µs to 274–391 µs. For comparison, one
stop-and-restart of a single idle block takes 200 µs (median).

## 3. Comparison

### 3.1 What passes between stages

| Program | Unit passed | Buffer size | Rate, frequency | Position, time | Loss |
|---|---|---|---|---|---|
| **SDRIAK** | Pointer swap, sample count | 1 000 000 samples per buffer, 2 per edge | Outside the stream | Only at network prebuffers | Not reported |
| Upstream SDR++ | Same | 1 000 000 samples per buffer | Outside the stream | None | Not reported |
| sdroxide | Slice, by function call | Reads up to 16 384 samples; driver ring 0.5 s | Asked of the source; list of (position, centre) | Sample counter | Counted at the ring |
| OnAir SDR | Slice, by function call | One ring, at least 1.5 s up to 11 MS/s, less above | Engine state; reset flag | Sample counter; UTC mark from the hardware | Counted; one deliberate skip, its length passed to the receiver |
| SDRangel | Iterator range, by function call; FIFO between threads | FIFO 0.64 s; scratch grows as needed | Message that overtakes samples | Time stamp in a signal | Logged and signalled |
| CubicSDR | Shared packet | Grows as needed, pooled | **In every packet** | None | Dropped at full queues; the source prints a message, a receiver queue drops silently |
| SatDump (`ndsp`) | Packet from a free list | Allocated from the input packet's size, 4–16 per edge | Fields exist, unused | None | Blocks |
| GNU Radio 3 | Circular buffer, many readers | 64 KiB default, filled by halves; raised to what the readers declare | Tags at the source | Sample-accurate tags | Overflow gives a new time tag |
| GNU Radio 4 | Circular buffer, many readers | 65 536 samples default; helper for a duration (0.05 s) | Tags; coupled to settings on request | Sample-accurate tags | Overflow tag from the SDR source, without a count |
| FutureSDR | Circular, or in-place buffer circuit | 32 KiB default; readers declare minimum items | Tags possible, not sent by its hardware source | Tags by index | Counted by the source, answered on request; not in the stream |
| ka9q-radio | Shared block of FFT bins | Fixed block time, ring of blocks | Front-end record under a lock | **Block number and sample index** | **Detected per reader; time and phase corrected** |
| sdrtrunk | Shared buffer | Queue bounded to 1 s of samples | Event, applied between buffers | Time stamp per buffer | Counted, logged |
| dump1090 | Buffer from a free list | Fixed, with overlap | Global | **Sample and system time** | **Flag and dropped count in the buffer** |
| PortaPack Mayhem | Small struct with pointer and count | Fixed DMA blocks | Rate in the struct | Time stamp field, not filled in the files read | Missed buffers counted globally |
| WDSP (Thetis) | Fixed-size block | Set per channel; rings at both ends | Setter rebuilds the ends | None | Late output becomes silence and an error code; input overwrite is not checked |
| csdr (OpenWebRX) | Circular buffer, many readers | Set at creation | Outside | None | Reader overtaken silently |
| OpenWebRX, OpenWebRX+ | csdr buffers, sample type checked when joined | Set at creation; 100 packets per client | Setters outside the samples | None | As csdr; a client with a full queue is disconnected |
| KiwiSDR | Ring of fixed blocks per channel | 32 blocks; 256 for wideband | Approximate frequency per block, used by decoders; flag on the first packet after a tune command | **Hardware clock count per block**, GPS time per packet | Counted at the FPGA, not told to the client |
| UberSDR | Packet in a queue per client | 100 audio packets, 30 spectra | **Rate and channel count in every audio packet** | **Sample count; capture time, or 0 if unknown** | Full queue skips packets; no counter found |
| PhantomSDR-Plus | Slice of a shared FFT | Three half-blocks | Fixed rate; each client has its bins | Frame number | A client that is behind skips frames |
| NovaSDR | Slice of a shared FFT | Pool of 512 input buffers; 128 audio and 8 waterfall packets per client | Client settings copied with each frame | Number of processed frames | Counted and logged; an input loss does not show in the frame number |
| PothosCore | Reference-counted chunk | Pool, 4 × 8 KiB default | Labels | Labels by index | – |
| suscan | Reference-counted buffer | Pool, 16 buffers default | Per-analyzer state; rate in spectrum messages | Time stamp in spectrum messages | Driver overflow retried without a report |
| rustradio | Circular buffer, many readers | 4 096 000 bytes default | Rate stored with the stream; tags once at the start | Tags by position | – |
| luaradio | Pipe between processes | Pipe | Rate asked upstream, checked before start | None | – |
| Quisk | Array, by function call | Fixed, 66 000 samples | Global state | None | Sequence errors counted |
| Linrad | Circular buffer, one writer | Powers of two, computed at start | Global state | Buffer pointers | – |
| UHD (driver) | Caller's array plus metadata | Set by the caller | Outside | **Hardware time per call** | **Overflow and sequence error, time of the gap** |
| SoapySDR (driver) | Caller's array, flags, time | Set by the caller | Outside | Hardware time, if the driver has it | Overflow code or flag, no count |
| SoapyRemote (driver) | Datagram with header | 42 MiB window, 1 500-byte datagrams | Outside | Sequence number, hardware time | Sequence gap logged only |
| libiio (driver) | Blocks lent to the driver and back | Count and size set by the caller | Outside | – | – |
| PipeWire | Shared buffer with optional metadata | Count and size agreed between neighbours | Format agreed per link | Time stamp, sequence number | `DISCONT` and `GAP` flags |
| GStreamer | Reference-counted buffer | Pool agreed between neighbours | Format event, in order with the data | Time stamps, offsets | `DISCONT` and `GAP` flags |
| FFmpeg | Reference-counted frame | Set per frame | **Rate and layout in every frame** | Time stamp and duration | – |

A dash means I did not find the feature in the files read.

### 3.2 Threads and reconfiguration

| Program | Threads | Rate change while running | Retune | Adding or removing a stage |
|---|---|---|---|---|
| **SDRIAK** | One per block; about 20 in a desktop WFM session | Stop blocks, set, restart | Command time | Stop neighbours, relink, restart |
| sdroxide | One engine thread; optional helpers for the spectrum | Rebuild all rate-dependent objects between blocks | Old centre used until the change has passed through | Between blocks, on the engine thread |
| OnAir SDR | One analysis thread; one spectrum thread; optional receiver thread | Full restart | Clear the ring, reset the receivers | Reset, or restart |
| SDRangel | One per device, one per channel | Message; channel reconfigures between blocks | Message | Message handled between blocks |
| CubicSDR | One per stage, plus a filter designer | Packet differs → filters built elsewhere → packets skipped until ready | Per packet | New demodulator built elsewhere, taken over between packets; a receiver brings its own threads |
| SatDump (`ndsp`) | One per block | Parameter on each block | Parameter | Splitter outputs added under a lock; end marker stops a branch |
| GNU Radio 3 | One per block | `lock()`/`unlock()` stops all threads | Tag, not acted on by stock blocks | Same; unchanged edges keep their buffers |
| GNU Radio 4 | One, or a pool with block lists | Setting, applied between work calls | Setting or tag | Message; workers pause, block is replaced |
| gqrx | GNU Radio 3 | `lock()`/`unlock()` | Setter | Full stop, disconnect, reconnect, start |
| ka9q-radio | One per channel, FFT workers | Channel's demodulator loop restarts | Next block; phase kept continuous | Channel threads start and stop alone |
| sdrtrunk | One per tuner, one per channel | Refused while channels are in use | Event, applied before the next buffer | Channels join and leave the channelizer |
| WDSP; piHPSDR uses it | One per channel | Input end rebuilt; internal rate kept | Outside | Fixed chain with switches |
| Quisk | One sound thread | Global value written by the display thread | Global value, read per block | Fixed chain with switches |
| Linrad | Fixed set, several for the FFTs | – | – | – |
| OpenWebRX, OpenWebRX+ | One per csdr stage, one pump per output | Rebuild the decimator only | Setter on the mixer | **Stop one stage, give its edges a new buffer; the others keep running** |
| KiwiSDR | One task for all input, one for sound per connection | Fixed | Command time; frequency also noted per block | Fixed chain with switches |
| PhantomSDR-Plus, NovaSDR | Reader, shared FFT, threads for the clients | Fixed | Other bins of the same FFT | Clients join and leave between frames |
| PipeWire | One or more real-time loops, one main thread | New format per link | – | Main thread edits; the loop applies it between cycles |
| Ardour | Audio callback plus workers | – | – | New graph chain built, shared pointer exchanged, old one deleted on a helper thread |
| JUCE graph | The audio callback | Prepare again | – | **New graph built elsewhere, pointer swapped, old one freed elsewhere** |
| GStreamer | One per queue | New format event | – | Block one connection, relink, unblock |
| FFmpeg filters | – | **Drain the old graph, then build a new one** | – | Same |
| FutureSDR, luaradio | Async tasks; one process per block | – | Message; – | No live edit found |

## 4. The programs in detail

### 4.1 sdroxide (Rust)

`crates/sdroxide-radio/src/{engine,source,backlog}.rs`,
`crates/sdroxide-rtlsdr/src/handle.rs`

- **One engine thread does everything.** Its loop takes pending commands, reads
  up to 16 384 samples from the source, and calls each consumer in turn: the
  spectrum, every receiver, the data decoders, the recorder. Only the spectrum
  analysers may run on a small private pool, on machines with four or more
  cores.
- **Buffers sized by time.** The ring between a USB driver and the engine holds
  0.5 s, with a lower limit. On overflow it drops the whole block and counts
  it.
- **Retunes compensated by position.** The engine counts samples read and keeps
  a list of (position, centre frequency). The source declares how late its
  stream runs through `stream_delay_s()`. The comment there gives the reason: a
  SunSDR2DX over a local socket was measured at 131 ms, while its command echo
  returned in 0.4 ms. The echo confirms the command, not the samples.
- **Rebuild.** `rebuild_receive_path()` drops and recreates everything that
  depends on the rate, between two reads. A lost source is reopened on a worker
  thread, with growing pauses, and adopted by the engine thread when it is
  ready.
- **Backlog guard.** It watches the lowest fill of the speaker buffer over 2 s.
  If more than 0.10 s is always left over, it cuts back to 0.05 s in one step.
- **Cost of the approach.** `engine.rs` has about 25 000 lines, and every
  consumer is wired in by hand.

Useful to us: compensation by sample position, a delay declared by the source,
the backlog guard.

### 4.2 OnAir SDR (C++20)

`core/include/dect2/common/{ring,stage_pipeline}.h`,
`core/src/engine/*.cpp`, `docs/threading.md`

- **One ring, one analysis thread.** The ring is a lock-free queue with one
  writer that never waits. `ringCapacityFor()` rounds up to a power of two, at
  least 1 048 576 samples. That gives 1.5 s or more up to 11 MS/s and less
  above.
- **One clean gap.** If more than half of the ring is waiting, the reader jumps
  to the newest sixteenth. A receiver loses one stretch of signal, not many
  small ones, and `markGap(skipped)` tells it how long the stretch was. This
  applies to live radios only; a recording waits for a slow receiver.
- **Threads only where they pay.** `StagePipeline` moves a receiver to its own
  thread at 4 MS/s and above on four or more cores. It has a bounded queue, a
  choice of dropping or blocking, and a `reset()` that returns only when no old
  block can still run. The project requires bit-identical output for any number
  of threads.
- **Rate change is a restart.** `restartIfRateChanged()` stops and starts the
  engine.
- **Retune is a reset.** `applyReset()` clears the ring and resets the
  receivers and the history.

Useful to us: the skip policy, the rule about identical output, optional
threads. Its answer to a change is to discard, which is simple and safe but
leaves a gap.

### 4.3 SDRangel (Qt, C++)

`sdrbase/dsp/{samplesinkfifo,dspdevicesourceengine,downchannelizer,dspcommands,wavfilerecord,sigmffilerecord}.*`,
`plugins/channelrx/demodnfm/*`

- **Threads at two places only.** One per device and one per channel, each
  behind a FIFO of 0.64 s. Inside a channel every stage is a direct call
  `feed(begin, end)`.
- **A format message.** `DSPSignalNotification(rate, centre frequency)` goes
  from the device to every channel, spectrum, recorder and display. Loops stop
  between blocks when a message is waiting, so no thread is ever joined for a
  setting.
- **The weak point.** The message and the samples use different queues. A
  channel resizes its FIFO when the message arrives and thereby discards what
  was queued; other consumers handle old samples with the new values.
- **Recorders follow.** While recording, every format message, a retune
  included, makes the WAV recorder start a new file and the SigMF recorder a new
  capture segment.

Useful to us: channel threads with direct calls inside, recorder behaviour, a
single message type for format changes.

### 4.4 CubicSDR (C++)

`src/sdr/{SoapySDRThread,SDRPostThread}.*`,
`src/demod/{DemodDefs.h,DemodulatorPreThread.cpp,DemodulatorWorkerThread.cpp}`

This is the closest match to the wish for buffers with auxiliary information.

- **Every packet states its rate and frequency.** Packets are shared between
  consumers without copying and come from a pool.
- **Consumers compare and adapt.** `if (inp->sampleRate != currentSampleRate)`
  starts a rebuild. The oscillator offset is computed from each packet's own
  centre frequency, so a retune is exact to the packet.
- **Filters are designed on another thread** and returned as a finished set.
  Packets at the new rate are skipped until it arrives.
- **The source cleans up.** It drains the driver before a rate change and after
  a retune, so old samples do not reach the first new packet.
- **Weak points.** One thread per stage, no sample position, no time stamp, no
  report of dropped packets to the consumer, and raw modem pointers inside
  packets.

Useful to us: the principle, almost as it stands.

### 4.5 SatDump (C++)

`src-core/common/dsp/buffer.h` (old), `src-core/dsp/**` (new, `ndsp`)

- The old framework uses the same double-buffer stream as ours, with the same
  1 000 000 constant. A second framework is being built beside it.
- In the new one each edge has a queue of full buffers and a queue of free
  ones. A block computes its output size from the incoming buffer's capacity
  and a declared ratio, and allocates on demand.
- An end marker travels through the queues as a special buffer, so a chain or
  one branch shuts down in order with the data.
- Blocks are registered by name with JSON parameters. Setting one returns
  whether the inputs or outputs changed.
- Rate and frequency fields exist on the ports, but I found no code that fills
  or follows them. There is still one thread per block.

Useful to us: sizes that follow from the packet, the end marker, and evidence
that a stream framework can be replaced step by step beside the old one.

### 4.6 GNU Radio 3 (C++) and gqrx

`gnuradio-runtime/lib/{flat_flowgraph,top_block_impl,block_executor}.cc`,
`gr-uhd/lib/usrp_source_impl.cc`; gqrx `src/applications/gqrx/receiver.cpp`

- **Declared needs.** A block states its decimation, history and output
  multiple. The runtime makes the buffer at least twice the largest reader's
  need, starting from 64 KiB.
- **Tags.** Key and value at an absolute sample position; positions are scaled
  through resamplers. Sources send `rx_time`, `rx_rate` and `rx_freq` at the
  start, after a change and after an overflow.
- **Two limits in practice.** The tag goes on the first packet after the
  command, which need not be the sample where the tuner moved. And in the C++
  and Python blocks of the library, only `throttle` and `file_meta_sink` act on
  `rx_rate`. The sink writes a new header, which suits a recorder well.
- **Rebuild.** `lock()` and `unlock()` stop every thread, build a new flat
  graph and restart. `merge_connections()` keeps the buffers of unchanged
  connections.
- **gqrx** avoids this for a demodulator change. It stops, disconnects
  everything, reconnects and starts; the comment says that `tb->lock()` "seems
  to hang occasionally".

Useful to us: sizes from declared needs, and keeping unchanged parts across a
rebuild. The tag mechanism is a warning: metadata that hardly any consumer reads
has little value.

### 4.7 GNU Radio 4 (C++23)

`core/include/gnuradio-4.0/{Port,Tag,Settings,Graph,Scheduler,Block,BlockMerging}.hpp`,
`docs/USER_API_Tag_mechanics.md`; from the separate blocks repository
`blocks/sdr/.../SoapySource.hpp`, `blocks/filter/.../DesignedFilter.hpp`

- **Ports declare minimum and maximum samples**, at compile time or run time.
- **Edge size from a duration.** `edgeBufferSizeFor(rate, seconds = 0.05)`
  rounds up to a power of two between 4 096 and 4 194 304 samples. Its comment
  makes our case: a fixed 65 536 samples is 27 ms at 2.4 MS/s and under 3 ms at
  24 MS/s. It is a helper for the application; in the two repositories only its
  own test calls it.
- **Tags** have standard names, among them `sample_rate`, `frequency`,
  `rx_overflow` and `n_dropped_samples`. A resampling block rewrites the rate
  as the tag passes. A tag changes a setting only where the application couples
  the two; the framework does not do it by itself. Once coupled, a filter does
  redesign itself when the rate tag changes.
- **Loss.** The SoapySDR source sends an overflow tag without a sample count,
  because the driver gives none. Some blocks do report and read
  `n_dropped_samples`.
- **Work is split at tags.** A chunk ends where the next tag begins, unless a
  port's minimum forbids it. The rules for all the exceptions take several
  pages of documentation.
- **Live editing.** Messages add, remove or replace a block. The scheduler
  waits until no worker is inside a work call, edits, and continues; threads
  are kept.
- **Fusion.** Blocks can be merged at compile time into one loop.

It needs a C++23 compiler, and its interfaces are still moving. Useful to us:
sizes from a duration, and editing while workers pause instead of exiting.

### 4.8 ka9q-radio (C)

`src/{filter,radio}.c`, `src/{filter,radio}.h`

- One forward FFT is shared by all channels. Each channel takes its bins and
  runs its own thread, so hundreds of channels share one input.
- **Blocks are numbered.** A channel waits for its next block number. If it is
  late, it knows by how much. If its block has already been overwritten it
  outputs silence for that block; two ring lengths behind, it jumps ahead.
- **The gap is repaired.** The number of skipped blocks advances the output
  time stamp and the oscillator phase, so later samples have the right time and
  the carrier stays continuous. The phase is also kept when a channel is
  retuned, but not when the front end is; a comment says so. Samples lost inside
  a USB driver are only logged.
- Commands take effect at a block start, on the channel's own thread. Changing
  the rate restarts only that channel's loop.

Useful to us: the best handling of loss in the whole comparison, and a cheap
one, since a counter is enough. The shared FFT is worth a separate look if many
VFOs become common.

### 4.9 sdrtrunk (Java)

`src/main/java/io/github/dsheirer/{buffer,util/Dispatcher,dsp/filter/channelizer}`

- Queues are bounded by samples, not by buffers, "because tuner buffer sizes
  vary widely"; the limit is 1 s. This is the exact fault of our 32-slot ring.
- A producer can be marked lossless, for example a recording played as fast as
  possible. Then queues wait up to 30 s instead of dropping, and every queue
  behind them becomes lossless too. We solve the same case by
  switching the ring off for the file source.
- The tuner's rate is locked while channels are in use, and changing it then
  raises an error.

Useful to us: bounds in samples, and a lossless mode as a property of the
source.

### 4.10 dump1090 (C)

`fifo.h`, `sdr_*.c`, `demod_2400.c`

A small program with the annotation done right. Each buffer has a sample clock
time, a system time, a `DISCONTINUOUS` flag and the number of dropped samples.
Every hardware driver fills them. The bladeRF one takes the loss from the
hardware's own time stamps; the others count what they could not store. The
demodulator checks the flag and starts afresh after a gap. readsb, a relative,
keeps the count in the buffer but uses it only for statistics and tuning of the
detector.

### 4.11 WDSP, as used in Thetis (C)

`Project Files/Source/wdsp/{channel,iobuffs,slew}.c`

- Each channel has an input rate, an internal rate and an output rate. Only the
  ends change with the hardware; the filters inside keep their design.
- Block sizes are fixed and set explicitly. Rings at both ends adapt them.
- Output is ramped down before a change of the internal rate or block size, and
  up after it, so that the change does not click. Each rebuild of the ends
  includes a fixed 25 ms sleep.

Useful to us: constant internal rates, and ramps as part of a change. Our VFO
already gives the demodulator a constant rate.

### 4.12 JUCE audio graph and GStreamer (C++, C)

Neither is a radio program. Both solve rebuilding well.

- **JUCE** (`juce_AudioProcessorGraph.cpp`): the message thread builds a
  complete plan for the new graph. The audio callback tries a lock at its
  start, swaps two pointers and goes on; if the lock is taken, it keeps the old
  plan for one more block. A timer frees the old plan, so the audio thread
  never frees memory. The builder adds the delays its nodes report and inserts
  delay lines where parallel paths differ.
- **GStreamer** (`additional/design/{events,latency,probes,bufferpool}.md`): a
  format event travels in order with the buffers and is remembered on each
  connection, so an element linked later receives it before its first buffer.
  Each element reports its minimum and maximum latency, and the pipeline adds
  them up. A live change blocks one connection, relinks and unblocks. A queue
  holds 1 s, 10 MB or 200 buffers by default and can be set to drop the newest or
  the oldest. A consumer that needs another format asks upstream to renegotiate.

Useful to us: the pointer swap, stages that report their delay, and the rule
that a late consumer must learn the format before its first sample. A header in
every packet satisfies the last one by itself.

### 4.13 Drivers: UHD, SoapySDR and vendor libraries

UHD `host/include/uhd/{types/metadata,usrp/multi_usrp}.hpp`; SoapySDR
`include/SoapySDR/{Constants.h,Errors.h,Device.hpp,Formats.hpp}`; the drivers
SoapyRTLSDR, SoapySDRPlay3 and SoapyHackRF (`Streaming.cpp`, `Settings.cpp`);
SoapyRemote `common/SoapyStreamEndpoint.cpp`; libiio `include/iio/iio.h`

- **Time per call.** UHD returns the hardware time of the first sample with
  every read. SoapySDR has the same, with a flag that says whether it is valid.
- **Loss.** Both report an overflow. With UHD, the missing length follows from
  the time in the error and the time of the next good read. With SoapySDR it
  follows only if the driver gives times.
- **Changes at a known time.** `set_command_time()` in UHD makes a retune take
  effect at a chosen device time. SoapySDR has `setCommandTime()`, marked
  deprecated in favour of `setHardwareTime()`; support depends on the driver.
- **SoapySDR defines a form, and drivers fill it differently.** The reader
  passes an array, a time-out and room for flags and time, and learns the
  preferred block from `getStreamMTU()`. Rate and centre frequency are not part
  of the answer.

| SoapySDR driver | On overflow | Time | After a setting change |
|---|---|---|---|
| RTL-SDR | Empties its queue, returns `OVERFLOW` | Always; counts lost buffers too, so **the gap has an exact length** | Drops the queue |
| SDRplay | Empties its queue, returns `OVERFLOW` | None | **Waits for the vendor library's change flag**, then drops what is queued |
| HackRF | Returns `OVERFLOW` | None | Not examined |
| SoapyRemote | Passes the code on; a gap in its own datagrams is only logged | Passed on | Not examined |

- **libiio** lends blocks to the kernel driver and gets them back, without a
  copy where the system allows. I found no field for time or loss on a block.

**What our own sources do with such reports** (read from the code):

| Source | What the driver offers | What we do |
|---|---|---|
| [sdrplay](../../source_modules/sdrplay_source/src/main.cpp) | Number of the first sample; flags for the callback in which frequency, rate or gain changed; reset | Ignore all of it |
| [airspy](../../source_modules/airspy_source/src/main.cpp), [airspyhf](../../source_modules/airspyhf_source/src/main.cpp), [hydrasdr](../../source_modules/hydrasdr_source/src/main.cpp) | `dropped_samples` with every transfer | Ignore it; HydraSDR shows the library's count of dropped buffers in its menu |
| [dragonlabs](../../source_modules/dragonlabs_source/src/main.cpp) | `drops` with every callback | Ignore it |
| [usrp](../../source_modules/usrp_source/src/main.cpp) | Error code and hardware time | Ignore both |
| [soapy](../../source_modules/soapy_source/src/main.cpp) | Overflow code, flags, time | Treat an overflow like a time-out |
| [limesdr](../../source_modules/limesdr_source/src/main.cpp) | Sample time stamp with every read; counts of overruns and dropped packets on request | Read neither |
| [bladerf](../../source_modules/bladerf_source/src/main.cpp) | Overrun flag, time stamp and valid count, in the stream format with metadata; a retune scheduled for a sample time | Open the format without metadata |
| [hermes](../../source_modules/hermes_source/src/hermes.cpp), [rfspace](../../source_modules/rfspace_source/src/rfspace_client.cpp), [spyserver](../../source_modules/spyserver_source/src/spyserver_protocol.h) | Sequence number in every packet | Do not look for gaps; RFspace uses the number to find the start of a run |
| [plutosdr](../../source_modules/plutosdr_source/src/main.cpp) | Status register of the transfer engine | Read it |
| [kiwisdr](../../source_modules/kiwisdr_source/src/main.cpp) | Sequence number in every packet | Count gaps and show them in the menu |

Useful to us: on such hardware the sample at which a retune took effect, or the
length of a loss, is known exactly, up to the settling time of the tuner. The
SDRplay case is the clearest: its library marks the very callback in which the
new frequency begins.

### 4.14 PipeWire and Ardour (C, C++)

PipeWire `spa/include/spa/buffer/meta.h`, `spa/include/spa/param/buffers.h`,
`doc/dox/internals/{scheduling,latency}.dox`; Ardour `libs/pbd/pbd/rcu.h`,
`libs/ardour/graph.cc`

- **PipeWire** separates one main thread, which configures, from real-time
  threads, which only process. Neighbours agree on the number, size and metadata
  of buffers before the first one flows. The optional header has flags, a time
  stamp and a sequence number. Each port reports a minimum and maximum latency,
  passed on in both directions.
- **Ardour** keeps shared structures behind a read-copy-update pointer: a writer
  copies, changes the copy and exchanges the pointer, while readers continue
  with the old one. The audio threads receive the finished graph as a shared
  pointer for one cycle. If one of them holds the last reference to an old
  graph, its deletion is passed to a helper thread.

Useful to us: two more mature programs that build beside and swap, and a small
fixed header in the design most like our proposal.

### 4.15 Quisk, Linrad and piHPSDR (C)

- **Quisk** (`quisk.c`, `sound.c`): one sound thread calls
  `quisk_process_samples()`, which does the whole receiver in place. It is the
  simplest form of the one-thread design. Everything else is global state.
- **Linrad** (`z_BUFFERS.txt`, `z_TIMING.txt`): circular buffers with documented
  owners. One creator and one consumer each have a pointer, further users keep
  their own. The program computes and shows the delay from antenna to
  loudspeaker, part by part.
- **piHPSDR** (`receiver.c`, `new_protocol.c`): takes the receiver's mutex,
  switches the receiver off, sets the new rate in WDSP and switches it on. It
  counts sequence errors of the network radio but does not tell the DSP.

Useful to us: a delay budget the user can read, as in Linrad.

### 4.16 Web receivers

These serve many listeners from one radio, so their pipelines had to solve
fan-out, slow consumers and changing settings. Our notes on their protocols are
in [kiwisdr-streams.md](kiwisdr-streams.md), [openwebrx.md](openwebrx.md) and
[ubersdr.md](ubersdr.md).

**OpenWebRX and OpenWebRX+** (Python over csdr; `csdr/chain/*.py`,
`owrx/{dsp,connection,source/__init__}.py`)

- A receiver is a Python list of csdr stages with buffers between them.
  `replace()`, `insert()` and `remove()` stop one stage, create a buffer for the
  new edge and leave the others running. The sample type is checked when two
  stages are joined; the rate is not.
- The rate, centre frequency and mode are properties wired to setters, so they
  act outside the samples, as with us. After the selector the rate is constant;
  an input rate change rebuilds the decimator only.
- A client whose queue of 100 packets is full is disconnected. It is a clear
  rule, but a hard one.
- OpenWebRX+ can print the tree of running stages, which helps when debugging.

**KiwiSDR** (C++; `rx/data_pump.cpp`, `rx/rx_sound.cpp`, `net/nbuf.cpp`)

- One task moves samples from the FPGA into a ring per channel. **Every block
  carries the hardware clock count of its first sample.** The GPS time of a
  sound packet is calculated from it, minus the filter delays, so the time stays
  right after a loss.
- One task per connection runs the whole receiver in a loop: filter, AGC,
  demodulator, noise reduction, compression.
- The "new frequency" flag goes on the first packet built after the command, so
  it marks the time of the command, not of the sample.
- The check for an overtaken reader compares positions already reduced to the
  ring size. It cannot detect a full lap, the same fault as in csdr and in our
  input ring. An overrun at the FPGA is detected, counted and followed by a
  reset, but clients are not told.
- Web-888 shares this code, with 128 blocks and the clock count set to zero.

**UberSDR** (Go, on top of ka9q-radio; `audio.go`, `capture_time.go`)

- Rate and channel count are written into each packet when it is queued. The
  comment gives our argument: by the time the packet is taken out, both "may
  already reflect a new mode, causing the packet header to lie".
- The capture time comes from pairs of sample count and time published by the
  radio. A pair is valid until the count breaks. If the result is implausible
  the packet carries "unknown" and not a guess.
- A slow client loses packets from its own queue and nobody else's.

**PhantomSDR-Plus** (C++; `src/{fft,signal,websocket}.cpp`) and **NovaSDR**
(Rust; `crates/novasdr-server/src/dsp_runner.rs`)

- One FFT covers the whole input. Each listener gets a slice of its bins, and a
  small inverse transform does the filtering and decimation. A retune picks
  other bins.
- PhantomSDR-Plus skips the FFT when nobody listens, and skips a client with
  more than 50 000 bytes waiting.
- NovaSDR separates reader, DSP and network. Each queue is bounded by a number
  of packets that suits its content: 128 for audio, 8 for the waterfall. Full
  queues drop and count. Settings are copied once per frame and handed over with
  the samples, so one frame never sees two settings.

Useful to us: a queue and a drop counter per consumer; stamping at the moment of
queueing; a (position, time) pair with an explicit "unknown"; settings copied
once per packet; replacing one stage while the others run. For a server with
several listeners, one shared forward FFT.

### 4.17 DSP libraries and FFmpeg

These do not move samples between threads. What matters here is how a stage
tells its caller about sizes, delay and changes.

| Library | Output size known before the call | Delay | Rate change while running | Reset, copy | Licence |
|---|---|---|---|---|---|
| liquid-dsp | `resamp_get_num_output(n)` | `_get_delay()` on resamplers | `resamp_set_rate()` | Both | MIT |
| libsamplerate | Reports input used and output made | – | Ratio glides within a call, or steps | Both | BSD, 2-clause |
| soxr | – | `soxr_delay()` | `soxr_set_io_ratio()` over a given number of samples | Reset | LGPL 2.1+ |
| r8brain | `getMaxOutLen(maxIn)` | `getLatency()`, plus a fraction | Not found | Reset | MIT |
| KFR | Exact, in both directions | `get_delay()` | Not found | Reset | GPL 2+ or commercial |
| libswresample (FFmpeg) | `swr_get_out_samples(n)`, an upper bound | `swr_get_delay()` | `swr_set_compensation()` | Reset by new setup | LGPL |
| **SDRIAK** `dsp::` | Resampler and VFO only: `maxOutputBlock()`, `maxInputChunk()` | None | Stop, set, restart | Reset | GPL |

- **Sizes are asked for, not guessed**, in four of the six. r8brain has one base
  class for all its stages: maximum output for a maximum input, delay, clear,
  process. That is the interface we need between our stages.
- **Adjustable resampling is standard.** libsamplerate, soxr and libswresample
  all change the ratio smoothly while running. That is the tool for matching the
  clock of a radio to the clock of a sound card. libswresample does it from the
  time stamps alone, or drops and inserts samples when the difference is large.
- **FFmpeg lets every frame state its own format.** `fftools/ffmpeg_filter.c`
  compares each frame with what the filter graph was built for. If they differ,
  it first takes the remaining output from the old graph, then builds a new one
  and logs the reason. A converter given a frame of another format returns an
  error and does not convert wrongly.
- **VOLK** is in use here already. Its dispatcher chooses aligned or unaligned
  kernels per call, so a packet header in front of the samples must not cost the
  alignment.

Useful to us: the interface, not the code. Our own resampler and VFO kernels
already do the arithmetic; only the declaration of size and delay is missing.

### 4.18 Others, briefly

- **csdr**: circular buffers with many readers. The writer ignores its readers,
  and the fill level is calculated modulo the size, so an overtaken reader
  continues with wrong data and is not told.
- **PothosCore**: reference-counted buffers from pools, labels with position and
  width, graph changes collected and applied in one `commit()`.
- **luaradio**: one process per block by default. A block asks upstream for its
  rate, so no rate is ever typed in twice, and inputs with different rates are an
  error before the start. That is a good property.
- **FutureSDR**: async tasks and tags by index. An in-place circuit returns
  empty buffers to the first block.
- **rustradio**: each stream stores its sample rate, and a block declares how it
  changes it. Tags move through its resampler with exact positions. The RTL-SDR
  source can change rate and frequency while running, but nothing downstream is
  told.
- **suscan and sigutils**: reference-counted pools. The channelizer keeps the
  previous oscillator for one window after a frequency change.
- **PortaPack Mayhem**: the buffer struct carries the rate, on a
  microcontroller. The cost of a header is not an argument.
- **Upstream SDR++**: the stream has the same constant and carries only a count.

## 5. Lessons

1. **Put a small fixed header on every packet.** CubicSDR, dump1090 and Mayhem
   show that this is enough. A header by value needs no propagation rules, is
   seen by consumers that join late, and cannot be lost separately. PipeWire,
   FFmpeg, UberSDR and the drivers behind UHD and SoapySDR use the same form.
   Fill it in when the packet is queued, not when it is read.
2. **Change settings only at packet boundaries.** The source ends a packet
   where the format changes. That avoids the hardest part of GNU Radio 4.
3. **Count samples from the source, including lost ones.** Position answers
   where a retune took effect, how much was lost, and what time a sample has.
4. **Command time is not sample time.** Where hardware does not say when a
   change took effect, let the driver declare its delay. Where it does, as with
   UHD, use its time.
5. **Size by time, bound by memory.** The surveyed limits range from 0.05 s
   (GNU Radio 4 edges) over 0.5 s (sdroxide) and 0.64 s (SDRangel) to 1–1.5 s
   (sdrtrunk, OnAir SDR).
6. **Threads belong at boundaries**: driver, receiver, spectrum, disk, audio
   device. Between a demodulator and its de-emphasis they cost more than the
   work.
7. **Decide what happens when a consumer is late**, for each consumer: a
   receiver takes one clean gap, a spectrum skips frames, a file reader waits.
8. **Build beside, swap between blocks, free elsewhere.** Keep unchanged stages
   so that filters keep their history. FFmpeg's variant for a planned change:
   let the old chain finish its samples, then start the new one.
9. **Recorders must follow the format**, with a new file or segment.
10. **A stage declares its largest output and its delay.** Most of the resampler
    libraries do; ours should.
11. **Pass on what the driver says.** A loss count or a change flag costs
    nothing to forward and cannot be reconstructed later.
12. **Every consumer has its own queue and its own drop counter.** The web
    receivers show it at the largest scale: one slow listener must not reach the
    others. Say "unknown" when a time or a loss is not known.

## 6. Limits of this comparison

- I read the parts that move samples, not whole programs. "Not found" means not
  found in those files. The programs in §4.13 to §4.17 were read more briefly
  than the others.
- None of the other programs was built or run, and no public receiver was
  contacted. Their figures come from their own code, comments and documentation.
- The measurements cover one Windows machine. Android and Linux wake threads
  differently, and slow phones may behave differently with one thread per
  receiver.
- Closed programs (SDR#, SDRconnect, HDSDR, SDRuno, SpyServer, WebSDR) cannot
  be examined this way.

## 7. Commits read

| Program | Commit | Date |
|---|---|---|
| [sdroxide](https://github.com/dividebysandwich/sdroxide) | 4f9b6a7 | 2026-12-24 |
| [OnAir SDR](https://github.com/adswill/OnAir-SDR) | d411bcf | 2026-12-24 |
| [SDRangel](https://github.com/f4exb/sdrangel) | 663aa46 | 2026-12-27 |
| [CubicSDR](https://github.com/cjcliffe/CubicSDR) | 5bea285 | 2026-12-23 |
| [SatDump](https://github.com/SatDump/SatDump) | 9fee079 | 2026-10-22 |
| [GNU Radio 3](https://github.com/gnuradio/gnuradio) | ebfc0b0 | 2026-12-11 |
| [GNU Radio 4 core](https://github.com/gnuradio/gnuradio4-core) | bca7526 | 2026-12-25 |
| [GNU Radio 4 blocks](https://github.com/gnuradio/gnuradio4-blocks) | 3139583 | 2026-12-25 |
| [gqrx](https://github.com/gqrx-sdr/gqrx) | 5f5c9af | 2026-11-23 |
| [FutureSDR](https://github.com/FutureSDR/FutureSDR) | 42832f5 | 2026-10-20 |
| [ka9q-radio](https://github.com/ka9q/ka9q-radio) | 07c18d1 | 2026-12-27 |
| [sdrtrunk](https://github.com/DSheirer/sdrtrunk) | ed2c18f | 2026-12-27 |
| [dump1090](https://github.com/flightaware/dump1090) | 465e063 | 2026-10-17 |
| [Thetis (WDSP)](https://github.com/ramdor/Thetis) | 852bf0e | 2026-07-02 |
| [csdr](https://github.com/jketterl/csdr) | 1f15b8c | 2024-07-11 |
| [PothosCore](https://github.com/pothosware/PothosCore) | 4ca95cd | 2023-04-30 |
| [luaradio](https://github.com/vsergeev/luaradio) | 7346868 | 2025-06-28 |
| [suscan](https://github.com/BatchDrake/suscan) | d2ae7bd | 2026-12-12 |
| [sigutils](https://github.com/BatchDrake/sigutils) | ca7e195 | 2025-09-22 |
| [rustradio](https://github.com/ThomasHabets/rustradio) | e2b9811 | 2026-12-01 |
| [PortaPack Mayhem](https://github.com/portapack-mayhem/mayhem-firmware) | 4cfa4b0 | 2026-12-27 |
| [Upstream SDR++](https://github.com/AlexandreRouma/SDRPlusPlus) | cd06c7d | 2026-12-15 |
| [JUCE](https://github.com/juce-framework/JUCE) | 2c30378 | 2026-12-19 |
| [GStreamer](https://github.com/GStreamer/gstreamer) | 7f9690e | 2026-12-15 |
| [UHD](https://github.com/EttusResearch/uhd) | 3b2706a | 2026-11-09 |
| [SoapySDR](https://github.com/pothosware/SoapySDR) | 756886f | 2026-12-02 |
| [PipeWire](https://github.com/PipeWire/pipewire) | 3181412 | 2026-12-22 |
| [Ardour](https://github.com/Ardour/ardour) | 60aa26b | 2026-12-27 |
| [Quisk](https://github.com/jimahlstrom/quisk) | 96c7d12 | 2026-12-08 |
| [Linrad](https://github.com/fventuri/linrad) | 362a488 | 2026-10-17 |
| [piHPSDR](https://github.com/dl1ycf/pihpsdr) | c72c66e | 2026-12-19 |
| [readsb](https://github.com/wiedehopf/readsb) | 621ea2f | 2026-12-26 |
| [KiwiSDR](https://github.com/jks-prv/KiwiSDR) | 3b57060 | 2026-09-01 |
| [Web-888](https://github.com/RaspSDR/server) | ede6d79 | 2026-12-27 |
| [OpenWebRX](https://github.com/jketterl/openwebrx) | 640c5b0 | 2024-12-11 |
| [OpenWebRX+](https://github.com/luarvique/openwebrx) | c82b19a | 2026-12-26 |
| [UberSDR](https://github.com/madpsy/ka9q_ubersdr) | 591dbf8 | 2026-12-27 |
| [PhantomSDR-Plus](https://github.com/Steven9101/PhantomSDR-Plus) | bc50038 | 2025-12-31 |
| [NovaSDR](https://github.com/Steven9101/NovaSDR) | 45b2951 | 2026-04-08 |
| [SoapyRemote](https://github.com/pothosware/SoapyRemote) | e7f1601 | 2026-12-26 |
| [SoapyRTLSDR](https://github.com/pothosware/SoapyRTLSDR) | 2085cbd | 2026-11-17 |
| [SoapySDRPlay3](https://github.com/pothosware/SoapySDRPlay3) | c7b8ea7 | 2026-12-22 |
| [SoapyHackRF](https://github.com/pothosware/SoapyHackRF) | 0b8d3f6 | 2026-10-27 |
| [libiio](https://github.com/analogdevicesinc/libiio) | a143c68 | 2026-12-22 |
| [liquid-dsp](https://github.com/jgaeddert/liquid-dsp) | a4635e0 | 2026-12-25 |
| [VOLK](https://github.com/gnuradio/volk) | a22b6de | 2026-11-30 |
| [libsamplerate](https://github.com/libsndfile/libsamplerate) | 0844c20 | 2026-08-13 |
| [soxr](https://github.com/chirlu/soxr) | 945b592 | 2018-02-24 |
| [r8brain-free-src](https://github.com/avaneev/r8brain-free-src) | 5792291 | 2026-11-11 |
| [KFR](https://github.com/kfrlib/kfr) | 0264374 | 2026-12-07 |
| [FFmpeg](https://github.com/FFmpeg/FFmpeg) | a2d9195 | 2026-12-27 |
