#pragma once

#include "arrays.h"
#include "math.h"
#include "bgnoise.h"
#include <utils/flog.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <atomic>
#include <deque>
#include <utility>

namespace dsp {

    // ported from https://github.com/rajivpoddar/logmmse/  by sannysanoff

    namespace logmmse {

        using namespace ::dsp::arrays;
        using namespace ::dsp::math;

        struct LogMMSE {
        private:
            static bool hasFiniteMagnitudes(const FloatArray& noise) {
                // Magnitudes are nonnegative, so any non-finite bin invalidates the sum.
                float total = 0.0f;
                volk_32f_accumulator_s32f(&total, noise.data(), noise.size());
                return std::isfinite(total);
            }

        public:
            struct SavedParamsC {
                int noise_history_len() {
                    if (nFFT < 1000) {
                        return 2000;
                    } else {
                        return 200;
                    }
                }

                // The per-bin arrays are in the split order of HalfPaddedFFT,
                // except for noise_mu2, which is in the order of frequency.
                std::deque<FloatArray> noise_history;      // chunks of nFFT*float
                std::deque<FloatArray> dev_history;
                FloatArray sums;      // sliding sum of last N noise_history
                FloatArray devs;      // sliding sum of dev_history

                FloatArray noise_mu2;
                FloatArray Xk_prev;   // empty until logmmse_sample() has run
                bool have_prev = false;   // Xk_prev holds a frame without zeros
                ComplexArray x_old;

                int Slen;
                int PERC;
                int len1;
                int len2;
                FloatArray win;
                int nFFT;
                std::unique_ptr<HalfPaddedFFT> fft;
                float aa = 0.98;
                float ksi_min;
                // Written by the TX-state handler on another thread, read on
                // the DSP thread.
                std::atomic<bool> hold{ false };

                void reset() {
                    noise_history.clear();
                    dev_history.clear();
                    Xk_prev.clear();
                    noise_mu2.clear();
                    x_old.clear();
                    backgroundNoiseCalculator.reset();
                }

                // Work buffers
                FloatArray sig;
                FloatArray inv_noise;
                FloatArray noise_avg;
                FloatArray dev_square;
                FloatArray noise_next;

                // Adopts the buffer of a finite frame. Once the history is full,
                // `noise` gets the buffer that dropped out, for the next frame.
                void add_noise_history(FloatArray& noise) {
                    if (noise.size() != nFFT) {
                        flog::info("ERROR noise.size() != nFFT: {} {}", (int)noise.size(), nFFT);
                        return;
                    }
                    noise_history.emplace_back(std::move(noise));
                    noise.clear();
                    // deque guarantees back() stays valid through the
                    // pop_front() trimming below (history length >= 200).
                    const FloatArray& latest = noise_history.back();
                    volk_32f_x2_add_32f(sums.data(), sums.data(), latest.data(), nFFT);
                    while (noise_history.size() > noise_history_len()) {
                        volk_32f_x2_subtract_32f(sums.data(), sums.data(), noise_history.front().data(), nFFT);
                        noise = std::move(noise_history.front());
                        noise_history.pop_front();
                    }

                    FloatArray diff;
                    if (dev_history.size() >= noise_history_len()) {
                        volk_32f_x2_subtract_32f(devs.data(), devs.data(), dev_history.front().data(), nFFT);
                        diff = std::move(dev_history.front());
                        dev_history.pop_front();
                    }
                    diff.resize(nFFT);
                    const float scale = 1.0f / (float)noise_history.size();
                    const float* __restrict l = latest.data();
                    const float* __restrict sum = sums.data();
                    float* __restrict dst = diff.data();
                    float* __restrict devSum = devs.data();
                    NR_VECTORIZE
                    for (int z = 0; z < nFFT; z++) {
                        const float d = l[z] - sum[z] * scale;
                        dst[z] = d * d;
                        devSum[z] += dst[z];
                    }
                    dev_history.emplace_back(std::move(diff));
                }

                BackgroundNoiseCalculator backgroundNoiseCalculator;

                void update_noise_mu2() {
                    auto nframes = noise_history.size();
                    if (nframes > 100 && !hold) {
                        noise_avg.resize(nFFT);
                        dev_square.resize(nFFT);
                        noise_next.resize(nFFT);
                        volk_32f_x2_interleave_32fc((lv_32fc_t*)noise_avg.data(), sums.data(), sums.data() + Slen, Slen);
                        volk_32f_x2_interleave_32fc((lv_32fc_t*)dev_square.data(), devs.data(), devs.data() + Slen, Slen);

                        const float scale = 1 / (float)nframes;
                        volk_32f_s32f_multiply_32f(dev_square.data(), dev_square.data(), scale, nFFT);
                        volk_32f_x2_multiply_32f(dev_square.data(), dev_square.data(), dev_square.data(), nFFT);
                        // after fft, rightmost and leftmost sides of real frequencies range are at the center of the resulting table.
                        // We exclude middle of the table from lookup
                        const int excluded = nFFT * 15 / 100;
                        std::fill(dev_square.begin() + nFFT / 2 - excluded + 1, dev_square.begin() + nFFT / 2 + excluded,
                                  BackgroundNoiseCalculator::ERASED_SAMPLE);

                        const float acceptible_stdev = backgroundNoiseCalculator.addFrame(dev_square);
                        const float* __restrict dev = dev_square.data();
                        const float* __restrict avg = noise_avg.data();
                        float* __restrict next = noise_next.data();
                        NR_VECTORIZE
                        for (int q = 0; q < nFFT; q++) {
                            const float mean = avg[q] * scale;
                            const float power = mean * mean;
                            next[q] = (dev[q] < acceptible_stdev) ? power : 0.0f;
                        }

                        if (linearInterpolateHoles(next, nFFT)) {
                            std::swap(noise_mu2, noise_next);
                        }
                    }
                }
            };

            static void logmmse_sample(const ComplexArray &x, int Srate, SavedParamsC *params, int noise_frames) {
                params->Slen = floor(0.02 * Srate);
                if (params->Slen % 2 == 1) params->Slen++;
                params->PERC = 50;
                params->len1 = floor(params->Slen * params->PERC / 100);
                params->noise_history.clear();
                params->dev_history.clear();
                params->len2 = params->Slen - params->len1;         // len1+len2
                params->win = nphanning(params->Slen);
                params->win = div(mul(params->win, params->len2), npsum(params->win));
                params->nFFT = 2 * params->Slen;
                params->fft = std::make_unique<HalfPaddedFFT>(params->win);
                params->sums = npzeros(params->nFFT);
                params->devs = npzeros(params->nFFT);

                flog::debug("logmmse: sampling noise, srate={}, Slen={}, nFFT={}", Srate, params->Slen, params->nFFT);
                auto noise_mean = npzeros(params->nFFT);
                int validFrames = 0;
                for (int j = 0; j < params->Slen * noise_frames; j += params->Slen) {
                    params->fft->forward(x.data() + j);
                    FloatArray noise(params->nFFT);
                    volk_32fc_magnitude_32f(noise.data(), (const lv_32fc_t*)params->fft->spectrum(), params->nFFT);
                    if (!hasFiniteMagnitudes(noise)) { continue; }
                    noise_mean = addeach(noise_mean, noise);
                    ++validFrames;
                    if (!params->hold) { params->add_noise_history(noise); }
                }
                params->noise_mu2.resize(params->nFFT);
                volk_32f_x2_interleave_32fc((lv_32fc_t*)params->noise_mu2.data(), noise_mean.data(), noise_mean.data() + params->Slen, params->Slen);
                // With no valid calibration frames, start with zero noise power.
                params->noise_mu2 = div(params->noise_mu2, std::max(validFrames, 1));
                params->noise_mu2 = npmavg(params->noise_mu2, 120);
                params->noise_mu2 = muleach(params->noise_mu2, params->noise_mu2);
                params->Xk_prev = npzeros(params->nFFT);
                params->have_prev = false;
                params->x_old = npzeros_c(params->len1);
                params->ksi_min = ::pow(10, -25.0 / 10.0);
            }

            // maxInput caps how much of x is consumed in one pass (-1 = all of it),
            // so a large backlog can be drained in bounded chunks without copying.
            static ComplexArray logmmse_all(const ComplexArray &x, SavedParamsC *params, int maxInput = -1) {
                int inputLen = (int)x.size();
                if (maxInput >= 0 && maxInput < inputLen) {
                    inputLen = maxInput;
                }
                auto Nframes = floor(inputLen / params->len2) - floor(params->Slen / params->len2);
                params->update_noise_mu2();
                const int nFFT = params->nFFT;
                const int Slen = params->Slen;
                const int len1 = params->len1;
                HalfPaddedFFT& fft = *params->fft;
                params->inv_noise.resize(nFFT);
                float* invNoise = params->inv_noise.data();
                volk_32fc_deinterleave_32f_x2(invNoise, invNoise + Slen, (const lv_32fc_t*)params->noise_mu2.data(), Slen);
                NR_VECTORIZE
                for (int z = 0; z < nFFT; z++) {
                    // Digital silence has no noise power at all.
                    const float power = invNoise[z];
                    invNoise[z] = 1.0f / ((power > 1e-30f) ? power : 1e-30f);
                }
                ComplexArray xfinal(Nframes * params->len2);
                for (int k = 0; k < Nframes * params->len2; k += params->len2) {
                    fft.forward(x.data() + k);

                    params->sig.resize(nFFT);
                    float* sig = params->sig.data();
                    const lv_32fc_t* spec = (const lv_32fc_t*)fft.spectrum();
                    lv_32fc_t* product = (lv_32fc_t*)fft.product();
                    const bool first = !params->have_prev;
                    bool zeros = false;
                    // In blocks, so that the steps find their data in the L1 cache.
                    static constexpr int BLOCK = 1024;
                    float gain[BLOCK];
                    for (int start = 0; start < Slen; start += BLOCK) {
                        const int n = std::min(BLOCK, Slen - start);
                        float* even = sig + start;
                        float* odd = sig + Slen + start;
                        volk_32fc_magnitude_32f(even, spec + start, n);
                        volk_32fc_magnitude_32f(odd, spec + Slen + start, n);
                        if (!npall(even, n) || !npall(odd, n)) {
                            // for some reason fft returns 0 instead if small value:
                            // take the bin below, which is in the other half
                            for (int z = 0; z < n; z++) {
                                if (even[z] == 0 && start + z > 0) { even[z] = odd[z - 1]; }
                                if (odd[z] == 0) { odd[z] = even[z]; }
                            }
                        }
                        for (int bin : { start, Slen + start }) {
                            float* prev = params->Xk_prev.data() + bin;
                            ::dsp::math::logmmseGain(n, sig + bin, invNoise + bin, prev, params->aa, params->ksi_min, first, gain);
                            zeros |= !npall(prev, n);
                            volk_32fc_32f_multiply_32fc(product + bin, spec + bin, gain, n);
                        }
                    }
                    params->have_prev = !zeros;
                    if (!params->hold && hasFiniteMagnitudes(params->sig)) {
                        params->add_noise_history(params->sig);
                    }
                    fft.inverse();

                    // Overlap-add
                    const float scale = 1.0f / nFFT;
                    const float* __restrict even = (const float*)fft.even();
                    const float* __restrict odd = (const float*)fft.odd();
                    const float* __restrict oldF = (const float*)params->x_old.data();
                    float* __restrict outF = (float*)(xfinal.data() + k);
                    NR_VECTORIZE
                    for (int z = 0; z < 2 * len1; z++) { outF[z] = oldF[z] + (even[z] + odd[z]) * scale; }
                    float* __restrict nextF = (float*)params->x_old.data();
                    NR_VECTORIZE
                    for (int z = 0; z < 2 * len1; z++) { nextF[z] = (even[2 * len1 + z] + odd[2 * len1 + z]) * scale; }
                }
                return xfinal;
            }

        };

    }
}
