# DSP pipeline redesign: packets with a header, one thread per receiver

- **Date** 2026-12-27
- **Status** current: proposed, nothing implemented
- **Basis** [dsp-pipelines.md](../research/dsp-pipelines.md) (other programs,
  measurements), [dsp-pipeline.md](../design/dsp-pipeline.md) (what exists)
- **Relation to other plans** [architecture-review.md](architecture-review.md)
  places this design among the other shortcomings and gives the overall order:
  steps 0–2 here are its stage 2, step 3 its stage 4, steps 4–6 its stage 5.
  This works out §4.2 "Fewer DSP threads" of
  [threading-review.md](threading-review.md). It makes the proposals in §5.1 and
  §5.2 of [buffer-size-requirements.md](../design/buffer-size-requirements.md)
  unnecessary once step 3 is done.

## 1. Goals

1. A sample is always processed with the rate and centre frequency it was
   received with.
2. Every loss is counted, and reaches the consumer as one gap of known length.
3. Buffer sizes follow from the rate, a duration and what the stages declare.
   No block relies on a global constant.
4. The receiver chain can be changed while running, without joining a thread.
5. Delay can be read out, and a backlog after a stall goes away by itself.
6. Existing decoder modules and third-party plugins keep working unchanged.

Not goals: a general flow-graph runtime, a tag system, or a new plugin
interface.

## 2. Target

```
driver thread ─► IqWriter ─► packets ─┬─► receiver queue ─► receiver thread ─► audio
                 (header)   (shared,  │                     VFO · IF · demod · AF
                             read     ├─► spectrum queue ─► FFT thread
                             only)    ├─► recorder queue ─► file thread
                                      └─► adapter ────────► dsp::stream for old modules
```

Threads remain where rates or deadlines differ: driver, receiver, spectrum,
disk, audio device. Inside a receiver, stages are plain calls.

### 2.1 The packet header

```cpp
namespace dsp {
    struct StreamFormat {
        double sampleRate = 0.0;       // Hz
        double centerFrequency = 0.0;  // Hz, the radio frequency at 0 Hz
    };

    struct PacketHeader {
        static constexpr uint32_t kRestart  = 1u << 0;  // no relation to earlier samples
        static constexpr uint32_t kSettling = 1u << 1;  // the tuner may still be moving

        uint64_t firstSample = 0;  // position in the stream, lost samples included
        StreamFormat format;
        int count = 0;
        uint32_t flags = 0;
    };
}
```

The header takes 32 bytes (calculated). Rules:

- **The format holds for the whole packet.** The writer ends a packet where the
  format changes. No consumer handles a change inside a packet.
- **The position reveals loss.** A consumer expects
  `firstSample == previous.firstSample + previous.count`; the difference is the
  gap. A separate loss field is not needed, and could not be right in a packet
  shared by consumers that lose different amounts.
- **An unknown loss is a restart**: reconnect, file seek, a driver that reports
  an overflow without a count.
- **Time is separate.** A source that knows the time publishes a pair (sample
  position, UTC). Every sample's time follows from it until the next restart.
  Without a valid pair the time is unknown, and is reported so, never guessed.
- **The header is filled in when the packet is queued**, from values the writer
  owns. A value looked up when the packet is read may already belong to later
  samples.
- **The samples stay aligned.** Header and samples are separate fields of the
  packet, so VOLK keeps its aligned kernels.

### 2.2 Packets and queues

- Packets come from a pool and are reference counted. Consumers read the same
  memory; the splitter's copy per consumer goes away.
- Each consumer has its own queue, bounded in samples, with a stated policy:

| Consumer | When its queue is full |
|---|---|
| Receiver | Discard the backlog down to a small reserve: one gap |
| Spectrum | Keep only the newest |
| Recorder | Drop and note the gap in the file or log |
| Any, with a file as the source | The writer waits; nothing is lost |

- A slow consumer loses its own packets only.
- The writer never waits for a live source. A source that can wait says so when
  it registers; the file source then needs no special case in the front end.
- Every queue counts what it drops and knows its highest fill. The counters are
  the first thing to build, because they are useful with today's ring too.

Queue length: 0.5 s, at most 128 MB per source (16 MB on 32-bit Android). These
are proposals, to be checked against the stall tolerance in
[input-source.md](../design/input-source.md) §4. The upper limit is chosen so
that no source in the table holds less time than today.

| Source and rate | Ring today, allocated | Ring today, time held | Proposed, allocated | Proposed, time held |
|---|---|---|---|---|
| KiwiSDR, 12 kS/s | 256 MB | 0.32 s | 0.05 MB | 0.5 s |
| RTL-SDR, 2.4 MS/s | 256 MB | 0.08 s | 9.6 MB | 0.5 s |
| SDRplay, 10 MS/s | 256 MB | 0.16 s | 40 MB | 0.5 s |
| KCSDR, 40 MS/s | 256 MB | 0.003 s | 128 MB | 0.4 s |
| LimeSDR, 61.44 MS/s | 256 MB | 0.16 s | 128 MB | 0.26 s |

All values are calculated for 8-byte samples. Today's memory is address space;
the resident part depends on the packet size.

### 2.3 Stages and the receiver chain

```cpp
struct StagePlan {
    StreamFormat output;
    int maxOutput = 0;          // samples, for the given maxInput
    double delaySeconds = 0.0;  // group delay plus re-blocking
};

template <class In, class Out>
class Stage {
public:
    virtual ~Stage() = default;
    virtual StagePlan plan(const StreamFormat& input, int maxInput) const = 0;
    virtual void configure(const StreamFormat& input, int maxInput) = 0;
    virtual int process(const PacketHeader& header, const In* in, Out* out) = 0;
    virtual void onGap(uint64_t lostSamples) {}
};
```

- **The chain sizes its buffers.** It asks each stage for its plan from first to
  last and allocates a few scratch buffers of the largest size. A stage that
  expands its input says so in `maxOutput`; no `[RATE-SIZED]` note is needed.
- **The chain limits the chunk.** Large packets are cut so that every
  intermediate result fits, as `RxVFOKernel::maxInputChunk()` does for the VFO.
- **Stages that need fixed blocks** (noise reduction, FFT) collect samples
  themselves and report the time in `delaySeconds`.
- **The total delay** is the sum over the stages plus the queue contents. It can
  be shown to the user and lets waterfall and audio be aligned.
- **Scalar parameters** (volume, squelch level, offset) stay atomics, read once
  per packet (`Param<T>` in threading-review.md §4.1).

At least 39 of the 62 files with a threaded block already have a
`process(count, in, out)` that a stage can call.

The interface follows r8brain, whose stages all answer three questions: largest
output for a given input, delay, and reset. liquid-dsp, KFR and libswresample
answer them too (dsp-pipelines.md §4.17). Our kernels know the first answer in
places (`RationalResampler::maxOutputBlock()`, `RxVFOKernel::maxInputChunk()`);
none states its delay.

### 2.4 Changing the chain while it runs

1. The control thread builds a new list of stages. Unchanged stages are taken
   over as the same objects, so filters keep their history.
2. It stores the list in an atomic pointer. It does not wait.
3. Between two packets the receiver thread takes the new list and puts the old
   one in a second pointer.
4. The control thread frees the old list later. The receiver thread never
   allocates or frees for a change made by the user.

User settings travel the same way: one plain value per receiver, published
together with the stages it needs, so that no packet sees half of a change
(architecture-review.md §4.3).

Rule: a stage that is part of a running chain is touched only by the receiver
thread. A stage that needs new filters is a new object.

When the sound changes abruptly, as with a new demodulator, the chain fades out
over the last packet and in over the first; 5 ms is a first guess.

### 2.5 Reacting to a format change

The receiver compares each header with the last one:

| Difference | Action |
|---|---|
| Centre frequency | VFO offset = wanted frequency − packet's centre. Mute while the wanted frequency lies outside the packet's span. Restart AGC, DC blocker and noise profile |
| Sample rate | `configure()` for the VFO; later stages see a constant rate and do nothing |
| Gap | `onGap()`: the oscillator phase advances by the lost samples; decoders resynchronise; short fade |
| `kRestart` | Reset all histories |
| `kSettling` | Mute audio and hold noise estimates; the spectrum may still draw |

Two consequences:

- **The VFO is given an absolute frequency**, not an offset. If the wanted
  frequency already lies inside the old packets' span, the user hears it at
  once from queued samples.
- **Reconfiguring on the receiver thread is acceptable at first.** Changing a
  VFO's input rate takes 0.83 ms (median) and 1.35 ms at most (measured); one
  5 888-sample packet at 2.4 MS/s lasts 2.45 ms (calculated). If that is too
  long on phones, build the stage elsewhere as in §2.4.

### 2.6 What a source does

```cpp
class IqWriter {
public:
    // Applies to samples that arrive delaySeconds after this call.
    void setFormat(const StreamFormat& format, double delaySeconds = 0.0);
    complex_t* begin(int& capacity);   // never nullptr; capacity in samples
    void commit(int count);
    void reportLost(uint64_t samples);
    void restart();
};
```

- A driver that states when a change took effect passes that on. A network
  server's block number or tag is the best case. UHD can also run a retune at a
  chosen device time (`set_command_time()`), which fixes the sample in advance.
- A driver that reports an overflow passes it on: `reportLost()` where the length
  is known, `restart()` otherwise.
- Otherwise the source declares a delay: its transfer buffers plus the device.
  One published measurement for a networked radio is 131 ms, so zero is not a
  safe default there. `kSettling` covers the uncertainty.
- A stream that ends by itself is reported with a reason. The common handling is
  in architecture-review.md §4.5.

What each driver allows (read from headers and driver sources; not tried):

| Source | Retune and rate change | Loss |
|---|---|---|
| SDRplay | Exact to the callback: `rfChanged`, `fsChanged` | Length from `firstSampleNum` |
| USRP | Exact, at a chosen device time | Length from the hardware time |
| bladeRF | Can be scheduled for a sample time | Overrun flag and time stamp, in the stream format with metadata |
| Airspy, Airspy HF+, HydraSDR, Dragonlabs | Declared delay | Sample count with every transfer |
| LimeSDR | Declared delay | Length from the time stamp of each read |
| SoapySDR | Declared delay | Length from the time if the driver sets it, as for RTL-SDR; otherwise only the fact |
| Hermes, RFspace | Declared delay | Length from the sequence number |
| SpyServer, KiwiSDR | As their markers do today | Gap in the sequence number |
| HackRF, RTL-SDR, Perseus, SDDC, FobosSDR | Declared delay | Nothing from the driver |

- The three existing rate barriers and the marker callbacks for the IQ window
  become calls to `setFormat()`.

### 2.7 Keeping latency down

After a stall the backlog stays, because the audio device paces the chain
(dsp-pipeline.md §6.4). The receiver watches the lowest fill of its queue over
2 s. If more than 100 ms is always left over, it cuts back to 50 ms with one
fade and counts the cut. The figures are sdroxide's and need checking on our
backends.

This repairs stalls. It does not match the clocks of radio and sound card, which
needs a resampler with a slightly movable ratio (architecture-review.md §4.4).

### 2.8 Compatibility

- `dsp::stream`, `dsp::block` and `dsp::chain` stay.
- **Old sources**: a reader takes `SourceHandler::stream` and stamps packets
  with the rate from `core::setInputSampleRate()` and the last tuned frequency.
  The stamp is set before the queue, so a backlog no longer matters; the delay
  inside the driver stays unknown until the source moves to `IqWriter`. Sources
  move one at a time.
- **Old consumers**: `createVFO()` and `bindIQStream()` keep returning streams,
  fed by an adapter. 13 modules use the first and 2 the second.
- **Server mode** builds no front end, so its protocol path changes only when
  its sources do. Its packets should then carry position and centre frequency.
  Today they carry a type and a size, plus a rate revision inside the
  compressor. The client knows when it asked for a retune, but not which samples
  follow it. The new fields need a version check with old clients and servers.

## 3. Steps

Each step can be released by itself. The first three bring most of the benefit.

### Step 0: tests for today's faults

Turn the measurements in dsp-pipelines.md §2.4 into tests under `core/tests`:
a retune and a rate change with a backlog, a marker after a stall, and a loss
in the ring. They fail or are marked as known until steps 1 and 2.

### Step 1: packets and queues in the front end

Replace `SampleFrameBuffer` and the IQ splitter with the packet pool and
per-consumer queues. Everything behind them is fed through adapters.

- *Files:* `core/src/dsp/buffer/`, `core/src/signal_path/iq_frontend.*`.
- *Gains:* bounded by time, loss counted and logged, spectrum no longer holds up
  audio, three threads become one.
- *Done when:* the ring-loss test passes, and the file source plays without loss
  and without switching buffering off.

### Step 2: the VFO reads the header

`RxVFO` takes packets and an absolute frequency. `setSampleRate()` no longer
stops the VFOs. Four mechanisms are then replaced by the header
(architecture-review.md §3.1): the rate revision in the server path, the
IQ-window markers of the KiwiSDR, SpyServer, UberSDR and OpenWebRX sources, the
window offset and mute functions in `VFOManager`, and
`setInputSampleRate(rate, true)`. The barrier in the MiriSDR source goes too.

- *Done when:* the retune and rate tests show 0 ms and at most 1 ms of wrongly
  tuned output after a 100 ms stall.

### Step 3: the receiver thread

The Radio module's VFO, IF chain, demodulator, AF chain and stream stage become
one chain on one thread.

- *Before starting:* measure one-thread WFM with noise reduction on a slow
  Android phone at the highest rate it supports. If it does not fit, allow a
  second thread after the VFO.
- *Gains:* about 7 threads fewer in a WFM session and no stream memory between
  stages; switching a demodulator becomes §2.4.
- *Done when:* output matches the current chain sample for sample in a steady
  state, for every mode.

### Step 4: recorder and IQ exporter

Baseband recording reads packets. On a format change it closes the file and
opens the next, or starts a new SigMF segment
([iq-file-formats.md](iq-file-formats.md)). Gaps are noted.

### Step 5: spectrum

FFT frames carry their centre frequency and span, so a waterfall row is drawn
where it was received. Applies to local FFTs; server spectra already do this.

### Step 6: sources, one by one

Move sources to `IqWriter`, starting with those that know most: SDRIAK server,
KiwiSDR and the other network receivers, then SDRplay and USRP, whose drivers
state changes and losses exactly, then the Airspy family. 34 source modules with
39 `swap()` calls are affected in total.

### Step 7: other decoders

Move a decoder when it is being changed anyway. Nothing requires it.

## 4. Fixes that need not wait

| Defect | Fix |
|---|---|
| The input ring loses 32 packets without a trace | Give it an explicit full state, count and log the loss |
| Eight sources ignore what their drivers report: SDRplay, Airspy, Airspy HF+, HydraSDR, Dragonlabs, USRP, LimeSDR, SoapySDR | Count and log it |
| Hermes, RFspace and SpyServer packets are not checked for gaps in their sequence numbers | Count and log gaps |
| The bladeRF stream is opened in the format without metadata, so an overrun is not reported | Use the format with metadata and count overruns |
| In bladeRF, LimeSDR and USRP the receive loop ends on an error, and Play stays on | Report the failure to the application |
| `IQFrontEnd::setDecimation()` sets the rate twice, so all VFOs and the spectrum are rebuilt twice | Set it once, after the chain is linked |
| The baseband noise reduction reads the front end's rate, a plain `double` written by the UI thread | Make the value atomic, or pass the rate to the block when it changes |
| A recording keeps its first sample rate: baseband if a remote server or the KiwiSDR changes the rate, audio if the output device's rate changes | End the file and start another when the rate changes |
| The OMLSA audio noise reduction follows the audio rate only while its menu is drawn | Subscribe to the stream's `srChange` event |

The ring loss was measured. The others were read from the code and not
reproduced.

## 5. What not to do

- **Adopt a flow-graph runtime.** GNU Radio 4 needs C++23 and its interfaces
  are moving. GNU Radio 3 stops all threads to change the graph. Either would
  replace the plugin interface.
- **Add tags as key-value maps.** They need propagation rules in every block.
- **Send format changes beside the samples**, by events or queues. That is the
  fault we have.
- **Run stages on a thread pool.** The work per stage is smaller than the
  hand-over.
- **Replace our DSP kernels with a library.** The interface is what we lack, not
  the arithmetic.
- **Share one FFT among all VFOs now.** ka9q-radio, PhantomSDR-Plus and NovaSDR
  gain from it with many channels; our sessions have few (assumed). Measure the
  cost of a VFO first. The packet design does not stand in the way.
- **Lower `STREAM_BUFFER_SIZE` further as a cure.** It moves the overflow risk
  without removing it.

## 6. Risks

| Risk | Answer |
|---|---|
| One thread per receiver is too slow on weak phones | Measurement before step 3; optional second thread |
| A long noise-reduction block delays the receiver | The queue absorbs it; the stage reports its delay |
| Declared source delays are wrong | `kSettling` mutes the doubtful part; a wrong value is no worse than today |
| Old and new paths live side by side for a long time | Adapters only at the front end and `createVFO()`; no mixed chains |
| Reusing stages across chains breaks the ownership rule | Debug assertion on the calling thread in `process()` and `configure()` |

The prototype tested the header, one bounded queue, format changes and chain
swaps. It did not test shared packets, several consumers, stage reuse, fades or
the backlog cut.

## 7. Open decisions

1. Queue length and memory limit (0.5 s and 128 MB are proposed).
2. Whether a retune should play queued samples from the old centre, as in §2.5,
   or discard them. Playing them avoids a gap; discarding is simpler.
3. Whether step 3 should cover the Radio module only, or offer the chain to
   other decoders from the start.
