#include "sonde_log.h"

#include <utils/flog.h>

uint64_t SondeLog::setFile(File file, std::optional<std::string> path) {
    uint64_t request;
    {
        std::lock_guard lock(mutex);
        if (retiring || pendingChanges >= 16) { return 0; }
        request = ++nextRequest;
        requested[file] = path ? request : 0;
        pending.emplace_back(FileChange{file, request, std::move(path)});
        ++pendingChanges;
    }
    schedule();
    return request;
}

void SondeLog::append(std::shared_ptr<const SondeFullData> point, uint64_t track) {
    {
        std::lock_guard lock(mutex);
        if (retiring || (!requested[GPX] && !requested[PTU])) { return; }
        if (pendingPoints >= 128) { ++dropped; return; }
        pending.emplace_back(Point{std::move(point), track});
        ++pendingPoints;
    }
    schedule();
}

bool SondeLog::tryTakeResult(File file, FileResult& result) {
    return results[file].tryTake(result);
}

void SondeLog::retire() {
    {
        std::lock_guard lock(mutex);
        if (retiring) { return; }
        retiring = true;
    }
    schedule();
}

void SondeLog::waitRetired() {
    std::unique_lock lock(mutex);
    finished.wait(lock, [this] { return retired; });
}

void SondeLog::schedule() {
    // Wakeups are replaceable. The underlying file changes and points remain
    // ordered in the queue, including accepted points that precede retirement.
    worker.submit([self = shared_from_this()] { self->drain(); });
}

void SondeLog::drain() {
    decltype(pending) batch;
    bool closeAfter;
    unsigned lost;
    {
        std::lock_guard lock(mutex);
        batch.swap(pending);
        closeAfter = retiring;
        lost = std::exchange(dropped, 0);
        pendingPoints = pendingChanges = 0;
    }

    for (auto& job : batch) {
        if (auto* change = std::get_if<FileChange>(&job)) { apply(std::move(*change)); }
        else { write(std::get<Point>(job)); }
    }
    if (lost) { flog::warn("Radiosonde file output dropped {} points while storage was busy", lost); }

    if (closeAfter) {
        gpx.deinit();
        ptu.deinit();
        {
            std::lock_guard lock(mutex);
            retired = true;
        }
        finished.notify_all();
    }
}

void SondeLog::apply(FileChange change) {
    bool opened = false;
    if (change.file == GPX) {
        if (change.path) { opened = gpx.init(change.path->c_str()); }
        else { gpx.deinit(); }
    } else {
        if (change.path) { opened = ptu.init(change.path->c_str()); }
        else { ptu.deinit(); }
    }
    if (!opened) {
        std::lock_guard lock(mutex);
        if (requested[change.file] == change.request) { requested[change.file] = 0; }
    }
    results[change.file].publish({change.request, opened, std::move(change.path).value_or("")});
}

void SondeLog::write(const Point& point) {
    const auto& data = *point.data;
    if (point.track != currentTrack) {
        gpx.stopTrack();
        currentTrack = point.track;
    }
    if (!data.serial.empty()) { gpx.startTrack(data.serial.c_str()); }
    gpx.addTrackPoint(data.time, data.lat, data.lon, data.alt, data.spd, data.hdg);
    ptu.addPoint(&data);
}
