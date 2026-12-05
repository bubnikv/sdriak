#include <gui/widgets/line_image_rows.h>

#include <array>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }
}

int main() {
    gui::LineImageRows rows(2, 4);
    auto* first = rows.acquire(3);
    for (int i = 0; i < 3; ++i) { std::memset(first + i * 8, 1 + i, 8); }
    check(rows.progress().rows == 0, "The producer exposed an unfinished batch");
    rows.release();

    auto* large = rows.acquire(10);
    for (int i = 0; i < 10; ++i) { std::memset(large + i * 8, 4 + i, 8); }
    rows.release();
    auto current = rows.progress();
    std::array<uint8_t, 32> staged{};
    check(current.rows == 13, "A batch larger than the growth size lost rows");
    check(rows.tryCopy(current, 2, 4, staged.data()) == 1 && staged[0] == 3,
          "A copy crossed the end of its CPU chunk");
    check(rows.tryCopy(current, 3, 4, staged.data()) == 4 && staged[0] == 4 && staged[24] == 7,
          "The renderer did not receive the requested bounded slice");

    std::mutex gate;
    std::condition_variable changed;
    bool writing = false, release = false;
    std::thread worker([&] {
        auto* pixel = rows.acquire(1);
        std::memset(pixel, 99, 8);
        std::unique_lock lock(gate);
        writing = true;
        changed.notify_one();
        changed.wait(lock, [&] { return release; });
        rows.release();
    });
    {
        std::unique_lock lock(gate);
        changed.wait(lock, [&] { return writing; });
        check(rows.tryCopy(current, 0, 1, staged.data()) == 0, "A busy producer stalled the renderer");
        rows.clear();
        check(rows.progress().rows == 0, "Clear did not immediately hide the previous generation");
        release = true;
    }
    changed.notify_one();
    worker.join();

    check(rows.progress().rows == 0, "A late publication resurrected cleared rows");
    auto* replacement = rows.acquire(1);
    std::memset(replacement, 42, 8);
    rows.release();
    check(rows.tryCopy(current, 0, 1, staged.data()) == 0, "Old snapshots reached the replacement image");
    check(rows.tryCopy(rows.progress(), 0, 1, staged.data()) == 1 && staged[0] == 42,
          "The new image retained pixels from the old generation");
}
