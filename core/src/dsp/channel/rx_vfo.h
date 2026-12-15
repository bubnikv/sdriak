#pragma once
#include <assert.h>
#include <cmath>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>
#include "frequency_xlator.h"
#include "../multirate/rational_resampler.h"
#include "../filter/fir.h"
#include "../taps/low_pass.h"

namespace dsp::channel {
    // Computation kernel: xlator -> resampler -> filter, all three of which are
    // kernels too, so the whole chain runs in place on the caller's buffer with
    // no output stream, worker or mutex anywhere inside it. Used directly by the
    // composites that fuse a VFO (CTCSSSquelch, the VOR receiver).
    //
    // The threaded VFO that IQFrontEnd hands out is RxVFO below. Note the naming
    // is inverted relative to FIRBlock/FastAGCBlock: RxVFO* is public API
    // (vfo_manager.h, iq_frontend.h) and has to keep its name.
    //
    // The caller must serialise all setters against each other, and must stop
    // the containing block's worker before calling any of them -- except
    // setOffset(), which only publishes an atomic, and setBandwidth(), which
    // takes filterMtx because the UI calls it while the worker is running.
    class RxVFOKernel {
    public:
        RxVFOKernel() {}

        RxVFOKernel(double inSamplerate, double outSamplerate, double bandwidth, double offset, int maxBlock = STREAM_BUFFER_SIZE, int maxOutput = 0) {
            init(inSamplerate, outSamplerate, bandwidth, offset, maxBlock, maxOutput);
        }

        // maxBlock bounds the input count. maxOutput, if positive, is the
        // capacity of the caller's destination: process() then accepts at most
        // maxInputChunk() samples, chosen so that the xlator's full-rate copy
        // and the resampler's output both fit, and the post-filter is sized
        // for that chunk. This matters when the output rate is above the input
        // rate (a VFO interpolating, e.g. WFM on a 12 kS/s KiwiSDR): sized from
        // maxBlock alone, the filter's delay line grows with the expansion
        // (~167 MB at 125/6) and the output overruns the destination.
        // maxOutput 0 keeps the old contract: count <= maxBlock, the caller's
        // buffer sized from maxOutputBuffer().
        void init(double inSamplerate, double outSamplerate, double bandwidth, double offset, int maxBlock = STREAM_BUFFER_SIZE, int maxOutput = 0) {
            _maxBlock = maxBlock;
            _maxOutput = maxOutput;
            _inSamplerate = inSamplerate;
            _outSamplerate = outSamplerate;
            _bandwidth = bandwidth;
            _offset = offset;
            filterNeeded = (_bandwidth != _outSamplerate);

            xlator.init(-_offset, _inSamplerate);
            // The xlator and the resampler see a full block; the filter runs
            // *after* the resampler and only ever sees what it emits.
            resamp.init(_inSamplerate, _outSamplerate, _maxBlock);
            _inChunk = inputChunkFor(_inSamplerate, _outSamplerate);
            _filterMax = filterMaxFor(_inSamplerate, _outSamplerate, _inChunk);
            // [RATE-SIZED] see doc/design/buffer-size-requirements.md §6.1
            filter.init(generateTaps(), filterMaxBlock());

            _ratesValid = true;
            _init = true;
        }

        void setInSamplerate(double inSamplerate) {
            assert(_init);
            if (_ratesValid && inSamplerate == _inSamplerate) { return; }

            // The post-resampler FIR always runs at _outSamplerate. Changing
            // only the source rate changes its required block capacity, not
            // the time spacing of the samples already in its history. The
            // containing worker is stopped, and unlike a stream this delay
            // line has no external reader. While bypassed, resizing is deferred
            // until setBandwidth() enables the filter again.
            // [RATE-SIZED] see doc/design/buffer-size-requirements.md §6.1
            const int wantedChunk = inputChunkFor(inSamplerate, _outSamplerate);
            const int wantedFilterMax = filterMaxFor(inSamplerate, _outSamplerate, wantedChunk);
            if (filterNeeded && wantedFilterMax != filter.maxBlock()) {
                filter.setMaxBlock(wantedFilterMax);
            }
            _inChunk = wantedChunk;
            _filterMax = wantedFilterMax;

            _inSamplerate = inSamplerate;
            xlator.setOffset(-_offset, _inSamplerate);
            _ratesValid = false;
            resamp.setInSamplerate(_inSamplerate);
            _ratesValid = true;
        }

        void setOutSamplerate(double outSamplerate, double bandwidth) {
            assert(_init);
            if (_ratesValid && outSamplerate == _outSamplerate) {
                setBandwidth(bandwidth);
                return;
            }

            const bool newFilterNeeded = (bandwidth != outSamplerate);
            const int wantedChunk = inputChunkFor(_inSamplerate, outSamplerate);
            const int wantedFilterMax = filterMaxFor(_inSamplerate, outSamplerate, wantedChunk);
            tap<float> newTaps;
            if (newFilterNeeded) {
                newTaps = generateTaps(bandwidth, outSamplerate);
                // Publish all throwing FIR state while the old resampler is
                // still coherent. If the resampler rebuild then fails it enters
                // its no-output mode, and a later rate setter retries because
                // _ratesValid remains false.
                filter.setTaps(std::move(newTaps), wantedFilterMax);
            }
            // A bypassed filter is resized from this when setBandwidth()
            // enables it again.
            _inChunk = wantedChunk;
            _filterMax = wantedFilterMax;

            // The FIR consumes the resampler's output. Its retained samples
            // use the old output sample spacing and cannot be mixed with the
            // new domain, even when the numerical block bound happens to stay
            // the same. No fade: restart the FIR from zero history. Do this
            // before the resampler rebuild so every failure/retry path also
            // carries coherent zero history into the pending output domain.
            filter.reset();

            _outSamplerate = outSamplerate;
            _bandwidth = bandwidth;
            filterNeeded = newFilterNeeded;
            _ratesValid = false;
            resamp.setOutSamplerate(_outSamplerate);
            _ratesValid = true;
        }

        void setBandwidth(double bandwidth) {
            assert(_init);
            if (bandwidth == _bandwidth) { return; }
            std::lock_guard<std::mutex> lck(filterMtx);
            const bool wasFilterNeeded = filterNeeded;
            _bandwidth = bandwidth;
            filterNeeded = (_bandwidth != _outSamplerate);
            if (filterNeeded) {
                // Passing the bound resizes the delay line only if it changed,
                // which happens only when a rate moved while the filter was
                // bypassed; otherwise the setters above kept it current.
                // filterMtx keeps process() out while it reallocates, and a
                // failed allocation leaves the filter on its old taps.
                // [RATE-SIZED] see doc/design/buffer-size-requirements.md §6.1
                filter.setTaps(generateTaps(), filterMaxBlock());
            }
            // A bypassed filter does not consume samples, so any history it
            // retained before the bypass is stale when it is enabled again.
            // Continuously active bandwidth-only changes preserve history.
            if (wasFilterNeeded != filterNeeded) { filter.reset(); }
        }

        void setOffset(double offset) {
            assert(_init);
            _offset = offset;
            xlator.setOffset(-_offset, _inSamplerate);
        }

        void reset() {
            assert(_init);
            xlator.reset();
            resamp.reset();
            filter.reset();
        }

        // Exact bound selected by the rational resampler, including capped
        // ratio approximation and retained polyphase phase.
        int maxOutputBlock() const {
            assert(_init);
            return resamp.maxOutputBlock();
        }

        int maxOutputBuffer() const {
            assert(_init);
            // xlator writes a full-rate block into the caller's destination
            // before the resampler reduces it, so the whole fused VFO needs at
            // least the input bound even when the final output is tiny.
            return (std::max)(_maxBlock, resamp.maxOutputBuffer());
        }

        // Preview a new input rate without mutating this live producer. Owners
        // use this to grow their destination before setInSamplerate() can make
        // the producer emit a larger block.
        int maxOutputBlockForInSamplerate(double inSamplerate) const {
            assert(_init);
            return multirate::RationalResampler<complex_t>::maxOutputBlockForRates(
                inSamplerate, _outSamplerate, _maxBlock);
        }

        int maxOutputBufferForInSamplerate(double inSamplerate) const {
            assert(_init);
            return (std::max)(_maxBlock,
                multirate::RationalResampler<complex_t>::maxOutputBufferForRates(
                    inSamplerate, _outSamplerate, _maxBlock));
        }

        // Any thread. A muted VFO still runs the whole chain, so its output
        // keeps its sample count and its filter history; it only writes
        // zeros.
        void setMuted(bool muted) { m_muted.store(muted, std::memory_order_release); }
        bool muted() const { return m_muted.load(std::memory_order_acquire); }
        // Any thread: zero the output for the next `inputSamples` input
        // samples (counted from the next processed block). Hides the
        // transient of an IQ-window commit. Replaces a running countdown.
        void muteFor(int inputSamples) { m_muteSamples.store((std::max)(0, inputSamples), std::memory_order_release); }

        // Most input samples process() accepts per call: maxBlock, or less
        // when init() was given an output capacity that a full block would
        // overrun. Callers with larger blocks split them.
        int maxInputChunk() const {
            assert(_init);
            return _inChunk;
        }

        // IN-PLACE: safe in practice (in == out). FrequencyXlator relies on
        // undocumented VOLK aliasing behavior; RationalResampler and FIR are
        // in-place safe and then run on out.
        inline int process(int count, const complex_t* in, complex_t* out) {
            assert(count <= _inChunk);
            const int inCount = count;
            xlator.process(count, in, out);
            count = resamp.process(count, out, out);
            // filterNeeded is written by setBandwidth() from the UI while this
            // worker runs, so it has to be read under the same mutex that
            // guards the taps it selects.
            {
                std::lock_guard<std::mutex> lck(filterMtx);
                if (filterNeeded) { filter.process(count, out, out); }
            }
            if (consumeMute(inCount) && count > 0) {
                std::memset((void*)out, 0, (size_t)count * sizeof(complex_t));
            }
            return count;
        }

    protected:
        // True when this block's output must be zeroed. A muteFor() that
        // lands while the countdown is updated wins over the update.
        bool consumeMute(int inCount) {
            int left = m_muteSamples.load(std::memory_order_acquire);
            if (left > 0) {
                m_muteSamples.compare_exchange_strong(left, (std::max)(0, left - inCount), std::memory_order_acq_rel);
                return true;
            }
            return m_muted.load(std::memory_order_acquire);
        }

        tap<float> generateTaps() const {
            return generateTaps(_bandwidth, _outSamplerate);
        }

        static tap<float> generateTaps(double bandwidth, double outSamplerate) {
            double filterWidth = bandwidth / 2.0;
            return taps::lowPass(filterWidth, filterWidth * 0.1, outSamplerate);
        }

        // Largest block the filter can be handed: the bound computed from the
        // ratio the resampler actually selected, for the largest chunk
        // process() accepts. Using the requested rates is unsafe because the
        // capped rational approximation can round upward or select
        // passthrough for a near-unity ratio.
        // [RATE-SIZED] see doc/design/buffer-size-requirements.md §6.1
        int filterMaxBlock() const {
            return _filterMax;
        }

        // Largest input count whose xlator copy and resampler output both fit
        // maxOutput, by bisection over the same rate plan the resampler
        // applies (its buffer bound grows monotonically with the input).
        int inputChunkFor(double inSamplerate, double outSamplerate) const {
            if (_maxOutput <= 0) { return _maxBlock; }
            using Resampler = multirate::RationalResampler<complex_t>;
            const auto fits = [&](int n) {
                return n <= _maxOutput && Resampler::maxOutputBufferForRates(inSamplerate, outSamplerate, n) <= _maxOutput;
            };
            if (fits(_maxBlock)) { return _maxBlock; }
            if (!fits(1)) { return 1; }
            int lo = 1;
            int hi = _maxBlock;
            while (lo < hi) {
                const int mid = lo + (hi - lo + 1) / 2;
                if (fits(mid)) { lo = mid; }
                else { hi = mid - 1; }
            }
            return lo;
        }

        static int filterMaxFor(double inSamplerate, double outSamplerate, int inChunk) {
            return multirate::RationalResampler<complex_t>::maxOutputBlockForRates(inSamplerate, outSamplerate, inChunk);
        }

        bool _init = false;
        // False only after a throwing resampler rebuild. Its failure mode emits
        // no samples; the members retain the pending rates, and the next rate
        // setter must retry even when it requests those same values.
        bool _ratesValid = false;
        int _maxBlock = STREAM_BUFFER_SIZE;
        // Destination capacity given to init(), 0 for none.
        int _maxOutput = 0;
        // Derived from the rates in each setter; see maxInputChunk().
        int _inChunk = STREAM_BUFFER_SIZE;
        int _filterMax = STREAM_BUFFER_SIZE;

        FrequencyXlator xlator;
        multirate::RationalResampler<complex_t> resamp;
        filter::FIR<complex_t, float> filter;
        // Guarded by filterMtx: written by setBandwidth() from the UI thread,
        // read by process() on the worker.
        bool filterNeeded = false;

        double _inSamplerate = 0.0;
        double _outSamplerate = 0.0;
        double _bandwidth = 0.0;
        double _offset = 0.0;

        std::atomic<bool> m_muted{false};
        std::atomic<int> m_muteSamples{0};

        std::mutex filterMtx;
    };

    // The threaded VFO handed out by IQFrontEnd. Owns the output stream and the
    // worker; all the signal processing lives in the kernel.
    class RxVFO : public Processor<complex_t, complex_t> {
        using base_type = Processor<complex_t, complex_t>;
    public:
        RxVFO() {}

        RxVFO(stream<complex_t>* in, double inSamplerate, double outSamplerate, double bandwidth, double offset, int maxBlock = STREAM_BUFFER_SIZE) {
            init(in, inSamplerate, outSamplerate, bandwidth, offset, maxBlock);
        }

        ~RxVFO() {
            // The owning members below are destroyed before ~block() runs, so
            // the worker must be joined here -- otherwise it keeps reading
            // buffers that have already been freed.
            if (!base_type::_block_init) { return; }
            base_type::stop();
        }

        void init(stream<complex_t>* in, double inSamplerate, double outSamplerate, double bandwidth, double offset, int maxBlock = STREAM_BUFFER_SIZE) {
            // The kernel writes into out.writeBuf; bound it by that capacity
            // so an interpolating VFO splits its input instead of overrunning.
            kernel.init(inSamplerate, outSamplerate, bandwidth, offset, maxBlock, out.capacity());
            base_type::init(in);
        }

        void setInSamplerate(double inSamplerate) { reconf([&]{ kernel.setInSamplerate(inSamplerate); }); }
        void setOutSamplerate(double outSamplerate, double bandwidth) { reconf([&]{ kernel.setOutSamplerate(outSamplerate, bandwidth); }); }
        void reset() { reconf([&]{ kernel.reset(); }); }

        // Both of these run while the worker runs. They are on the tuning path
        // (waterfall drag, rigctl, source retune) and stopping the worker there
        // stalls the whole IQ chain at mouse-event rate: the upstream splitter
        // blocks in swap() until the VFO restarts, and a worker that exits
        // between read() and flush() reprocesses the same block afterwards.
        // setOffset() is a lock-free atomic publish into the xlator;
        // setBandwidth() takes filterMtx in the kernel. ctrlMtx still serialises
        // both against the reconf() setters, which touch the same offset and
        // taps without filterMtx.
        void setOffset(double offset) {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            kernel.setOffset(offset);
        }

        void setBandwidth(double bandwidth) {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            kernel.setBandwidth(bandwidth);
        }

        // Lock-free, any thread; see RxVFOKernel.
        void setMuted(bool muted) { kernel.setMuted(muted); }
        void muteFor(int inputSamples) { kernel.muteFor(inputSamples); }

        // IN-PLACE: safe (in == out). Delegates to RxVFOKernel above.
        inline int process(int count, const complex_t* in, complex_t* out) {
            return kernel.process(count, in, out);
        }

        int run() {
            int count = base_type::_in->read();
            if (count < 0) { return -1; }

            const complex_t* in = base_type::_in->readBuf;
            const int chunk = kernel.maxInputChunk();
            if (count <= chunk) {
                int outCount = kernel.process(count, in, out.writeBuf);

                // Swap if some data was generated
                base_type::_in->flush();
                if (outCount) {
                    if (!out.swap(outCount)) { return -1; }
                }
                return outCount;
            }

            // Only when the VFO interpolates enough that a full input block
            // would overrun the output stream: publish one packet per chunk.
            // The input is released after the last chunk, since all of them
            // read from it.
            int total = 0;
            for (int offset = 0; offset < count; offset += chunk) {
                const int n = (std::min)(chunk, count - offset);
                const int outCount = kernel.process(n, in + offset, out.writeBuf);
                if (outCount) {
                    if (!out.swap(outCount)) {
                        base_type::_in->flush();
                        return -1;
                    }
                    total += outCount;
                }
            }
            base_type::_in->flush();
            return total;
        }

        RxVFOKernel kernel;

    private:
        template<class Func>
        void reconf(Func f) {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            dsp::block::TempStop guard(this);
            f();
        }
    };
}
