#pragma once
#include <dsp/block.h>
#include <dsp/stream.h>
#include <dsp/types.h>
#include <dsp/processor.h>
#include <utils/flog.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <vector>
#include "omlsa_mcra.h"

namespace dsp {

    // OMLSA-MCRA speech denoiser ("Audio NR2"), inserted into the radio's
    // stereo AF chain. Processes the left channel in fixed-point blocks and
    // outputs mono (L copied to R). Passthrough while `allowed` is off, while
    // accumulating less than one OMLSA block, or after a fatal failure.
    struct AFNR_OMLSA_MCRA : public Processor<stereo_t, stereo_t> {
        bool failed = false;
        dsp::omlsa_mcra omlsa_mcra;
        std::vector<stereo_t> buffer;
        std::vector<short> processIn;
        std::vector<short> processOut;
        bool allowed = false;

        // Audio rate of the AF chain this block sits in. Written by the UI
        // thread (from SinkManager), applied lazily in the DSP thread so the
        // OMLSA state is never re-initialized while a block is processed.
        std::atomic<int> targetSampleRate { 48000 };
        int appliedSampleRate = 0;

        void setAudioSampleRate(int sampleRate) {
            if (sampleRate > 0) { targetSampleRate = sampleRate; }
        }

        // Full scale of the audio is 1; louder samples are limited, invalid ones
        // become silence. The scale must not change: the denoiser holds back
        // audio of earlier blocks, which would come out at the wrong level.
        static constexpr float kMaxLevel = 4.0f;
        static constexpr float kScale = 32767.0f / kMaxLevel;
        static short toFixed(float sample) {
            // Rounded: cutting off the fraction distorts quiet audio.
            return std::isfinite(sample) ? (short)std::lrintf(std::clamp(sample, -kMaxLevel, kMaxLevel) * kScale) : 0;
        }

        // Falls to a third in 3 s. Shown in the menu.
        std::atomic<float> recentPeak { 0.0f };
        float peakDecay = 0.0f; // per block, whose duration depends on the rate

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

            // Everything that allocates. An exception must not leave the worker.
            try {
                const int rate = targetSampleRate.load(std::memory_order_relaxed);
                if (rate != appliedSampleRate) {
                    buffer.clear();
                    omlsa_mcra.setSampleRate(rate);
                    processIn.assign(omlsa_mcra.blockSize(), 0);
                    processOut.assign(3 * omlsa_mcra.blockSize(), 0);
                    peakDecay = std::pow(1.0 / 3.0, omlsa_mcra.blockSize() / (3.0 * rate));
                    appliedSampleRate = rate;
                }
                buffer.reserve(buffer.size() + count);
                buffer.insert(buffer.end(), readBuf, readBuf + count);
            }
            catch (const std::exception& e) {
                failed = true;
                buffer.clear();
                if (writeBuf != readBuf) { std::copy(readBuf, readBuf+count, writeBuf); }
                wrote = count;
                flog::error("Audio NR2 disabled: {0}", e.what());
                return;
            }

            // Process every whole block buffered. Processing one block per
            // call let the backlog, and with it the latency, grow without
            // limit whenever packets were larger than a block. One block
            // outputs at most 3 x blockSize samples; a block whose worst case
            // would not fit the output waits for the next call.
            const int blockSize = omlsa_mcra.blockSize();
            size_t consumed = 0;
            wrote = 0;
            while (buffer.size() - consumed >= (size_t)blockSize && wrote + 3 * blockSize <= capacity) {
                const stereo_t* block = buffer.data() + consumed;
                int peak = 0;
                for (int q = 0; q < blockSize; q++) {
                    processIn[q] = toFixed(block[q].l);
                    peak = std::max<int>(peak, std::abs(processIn[q]));
                }
                recentPeak = std::max(peak / kScale, recentPeak * peakDecay);
                int blockWrote = 0;
                if (!omlsa_mcra.process(processIn.data(), blockSize, processOut.data(), blockWrote)) {
                    // Not transient, so disable permanently instead of failing on
                    // every block. Pass the unprocessed rest through.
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
                    writeBuf[wrote + q].r = writeBuf[wrote + q].l = processOut[q] / kScale;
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
