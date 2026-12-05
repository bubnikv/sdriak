#pragma once

#include <algorithm>
#include <array>
#include <mutex>
#include <dsp/types.h>

// A bounded buffer per connection. Rendering can skip a contended batch
// and does its DSP after releasing the producer lock.
class ReceiverAudio {
public:
    static constexpr int Capacity = 4096;

    void push(const dsp::complex_t* samples, int count, int sampleRate) {
        if (count <= 0) { return; }
        std::lock_guard lock(mutex);
        if (rate != sampleRate) {
            size = 0;
            rate = sampleRate;
        }
        if (count > Capacity) {
            samples += count - Capacity;
            count = Capacity;
        }
        for (int i = 0; i < count; ++i) {
            const float sample = samples[i].re;
            audio[write] = {sample, sample};
            write = (write + 1) % Capacity;
        }
        size = std::min(Capacity, size + count);
    }

    int tryRead(dsp::stereo_t* output, int limit, int& sampleRate) {
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock || size == 0) { return 0; }
        const int count = std::min(size, limit);
        const int first = (write + Capacity - size) % Capacity;
        const int contiguous = std::min(count, Capacity - first);
        std::copy_n(audio.data() + first, contiguous, output);
        std::copy_n(audio.data(), count - contiguous, output + contiguous);
        sampleRate = rate;
        size -= count;
        return count;
    }

private:
    std::mutex mutex;
    std::array<dsp::stereo_t, Capacity> audio;
    int write = 0;
    int size = 0;
    int rate = 0;
};
