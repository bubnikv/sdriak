#pragma once
#include <dsp/block.h>
#include <dsp/stream.h>
#include <dsp/types.h>
#include <dsp/processor.h>
#include <utils/flog.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>
#include "omlsa_mcra.h"

namespace dsp {

    // OMLSA-MCRA speech denoiser ("Audio NR2"), inserted into the radio's
    // stereo AF chain. Processes the left channel in fixed-point blocks and
    // outputs mono (L copied to R). Passthrough while `allowed` is off, while
    // accumulating less than one OMLSA block, or after a fatal init failure.
    struct AFNR_OMLSA_MCRA : public Processor<stereo_t, stereo_t> {
        bool failed = false;
        dsp::omlsa_mcra omlsa_mcra;
        std::vector<stereo_t> buffer;
        bool allowed = false;

        // Audio rate of the AF chain this block sits in. Written by the UI
        // thread (from SinkManager), applied lazily in the DSP thread so the
        // OMLSA state is never re-initialized while a block is processed.
        std::atomic<int> targetSampleRate { 48000 };
        int appliedSampleRate = 0;

        void setAudioSampleRate(int sampleRate) {
            if (sampleRate > 0) { targetSampleRate = sampleRate; }
        }

        float scaled = 32767.0;      // amplitude shaper

        // IN-PLACE: safe (readBuf == writeBuf): the input is copied into
        // `buffer` before any output is written. `capacity` is what writeBuf
        // holds.
        void process(stereo_t *readBuf, int count, stereo_t *writeBuf, int &wrote, int capacity) {
            if (!allowed || failed) {
                if (writeBuf != readBuf) { std::copy(readBuf, readBuf+count, writeBuf); }
                wrote = count;
                buffer.clear();
                return;
            }

            int rate = targetSampleRate.load(std::memory_order_relaxed);
            if (rate != appliedSampleRate) {
                omlsa_mcra.setSampleRate(rate);
                appliedSampleRate = rate;
                buffer.clear();
            }
            buffer.reserve(buffer.size() + count);
            buffer.insert(buffer.end(), readBuf, readBuf + count);

            // Process every whole block buffered. Processing one block per
            // call let the backlog, and with it the latency, grow without
            // limit whenever packets were larger than a block. One block
            // outputs at most 3 x blockSize samples; a block whose worst case
            // would not fit the output waits for the next call.
            const int blockSize = omlsa_mcra.blockSize();
            std::vector<short> processIn(blockSize, 0);
            std::vector<short> processOut(3 * blockSize, 0);
            size_t consumed = 0;
            wrote = 0;
            while (buffer.size() - consumed >= (size_t)blockSize && wrote + 3 * blockSize <= capacity) {
                const stereo_t* block = buffer.data() + consumed;
                double max = 0;
                if (scaled < 32757) {
                    scaled += 10;
                }
                for (int q = 0; q < blockSize; q++) {
                    if (fabs(block[q].l) > max) {
                        max = fabs(block[q].l);
                    }
                    processIn[q] = block[q].l * scaled;
                }
                if (max > 32767/scaled) {
                    float newScaled = 32767 / max;
                    for (int q = 0; q < blockSize; q++) {
                        processIn[q] = block[q].l * newScaled;
                    }
                    scaled = newScaled;
                }
                int blockWrote = 0;
                if (!omlsa_mcra.process((short*)processIn.data(), blockSize, (short*)processOut.data(), blockWrote)) {
                    // Init/alloc failure while preparing the in-memory OM-LSA gain
                    // table - not transient, so disable permanently instead of
                    // re-initializing and failing on every block. Pass the
                    // unprocessed rest through.
                    flog::error("OMLSA processing failed, disabling Audio NR2");
                    failed = true;
                    const int rest = (int)(std::min)(buffer.size() - consumed, (size_t)(capacity - wrote));
                    std::copy(block, block + rest, writeBuf + wrote);
                    wrote += rest;
                    buffer.clear();
                    return;
                }
                consumed += blockSize;
                for (int q = 0; q < blockWrote; q++) {
                    writeBuf[wrote + q].r = writeBuf[wrote + q].l = processOut[q] / scaled;
                }
                wrote += blockWrote;
            }
            buffer.erase(buffer.begin(), buffer.begin() + consumed);
        }

        int run() override {
            int count = _in->read();
            if (count < 0) { return -1; }
            int wrote;
            process(_in->readBuf, count, out.writeBuf, wrote, out.capacity());
            _in->flush();
            if (!out.swap(wrote)) {
                return 0;
            }
            return 1;
        }
    };

}
