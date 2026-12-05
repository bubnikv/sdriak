#include "receiver_audio.h"

#include <array>
#include <cstdlib>
#include <iostream>

namespace {
    void require(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }
}

int main() {
    ReceiverAudio buffer;
    std::array<dsp::complex_t, 2 * ReceiverAudio::Capacity> input;
    std::array<dsp::stereo_t, ReceiverAudio::Capacity> output;
    for (size_t i = 0; i < input.size(); ++i) {
        input[i] = {static_cast<float>(i), -99};
    }

    int rate = 0;
    buffer.push(input.data(), ReceiverAudio::Capacity + 100, 12000);
    buffer.push(input.data() + ReceiverAudio::Capacity + 100, 50, 12000);
    const int first = buffer.tryRead(output.data(), 4000, rate);
    require(first == 4000 && rate == 12000, "A frame exceeded its read limit");
    for (int i = 0; i < first; ++i) {
        require(output[i].l == i + 150 && output[i].r == i + 150, "Overflow lost the newest contiguous audio");
    }
    const int remaining = buffer.tryRead(output.data(), ReceiverAudio::Capacity, rate);
    require(remaining == ReceiverAudio::Capacity - first, "Reading lost the buffered tail");
    require(output[0].l == 4150 && output[remaining - 1].l == 4245, "The leftover audio was out of order");

    buffer.push(input.data(), 20, 12000);
    buffer.push(input.data() + 200, 3, 20250);
    require(buffer.tryRead(output.data(), 100, rate) == 3 && rate == 20250 && output[0].l == 200,
            "A rate change leaked audio sampled at the old rate");
    require(buffer.tryRead(output.data(), 100, rate) == 0, "A consumed frame was delivered twice");
}
