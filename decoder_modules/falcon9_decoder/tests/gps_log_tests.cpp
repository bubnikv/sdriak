#include "gps_log.h"

#include <cstdlib>
#include <iostream>

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }
}

int main() {
    FalconGpsLog log;
    for (int i = 0; i < 1000; ++i) { log.append(std::to_string(i) + "\r\n"); }
    size_t next = 1000 - FalconGpsLog::PendingLines;
    uint64_t dropped = 0;
    for (;;) {
        auto batch = log.tryTake();
        if (!batch.count) { break; }
        check(batch.count <= FalconGpsLog::LinesPerFrame, "A log transfer exceeded its frame budget");
        dropped += batch.dropped;
        for (size_t i = 0; i < batch.count; ++i) {
            check(batch.lines[i] == std::to_string(next++), "Backpressure corrupted the latest log lines");
        }
    }
    check(next == 1000 && dropped == 1000 - FalconGpsLog::PendingLines, "Log loss was not reported");

    log.append("old\nrecord\n");
    log.clear();
    check(log.tryTake().count == 0, "Clear left undelivered lines from the previous generation");
    log.append("new\r\nrecord");
    auto batch = log.tryTake();
    check(batch.dropped == 0 && batch.count == 2 && batch.lines[0] == "new" && batch.lines[1] == "record",
          "A replacement recording did not start cleanly");
}
