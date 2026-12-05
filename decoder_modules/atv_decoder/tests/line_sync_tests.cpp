#include "linesync.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>

using namespace std::chrono_literals;

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    void run(LineSync& sync, dsp::stream<float>& input) {
        sync.start();
        for (int i = 0; i < input.capacity(); ++i) {
            input.writeBuf[i] = i % LINE_SIZE < 60 ? -0.85f : -0.3f;
        }
        check(input.swap(input.capacity()), "Input rejected the video fixture");
        int expectedLock = 0;
        int peakLock = 0;
        for (int i = 0; i < 12; ++i) {
            check(sync.out.read_for(2s) == 1, "Line sync did not publish one typed video line");
            const auto& line = *sync.out.readBuf;
            const auto lowest = std::min_element(line.samples, line.samples + LINE_SIZE) - line.samples;
            const bool locked = lowest < SYNC_R_END || lowest >= SYNC_L_START;
            expectedLock = std::clamp(expectedLock + (locked ? 1 : -1), 0, MAX_LOCK);
            check(line.horizontalLock == expectedLock, "A line carried another line's sync state");
            peakLock = std::max(peakLock, expectedLock);
            check(line.samples[LINE_SIZE / 2] < -0.1f, "Line samples did not survive the typed handoff");
            sync.out.flush();
        }
        check(peakLock > 0, "The input fixture did not exercise changes in lock state");
        // Leave the DSP producer backed up on its next line. Stop and reset
        // must drop it, so a replacement starts with a new lock history.
        sync.stop();
        input.flush();
        sync.reset();
    }
}

int main() {
    dsp::stream<float> input(32 * LINE_SIZE);
    LineSync sync(&input, 1.0f, 1e-6f, 1.0f, 0.05f);
    sync.setFastLock(false);
    run(sync, input);
    run(sync, input);
}
