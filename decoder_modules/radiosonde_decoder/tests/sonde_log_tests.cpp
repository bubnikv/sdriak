#include "sonde_log.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

namespace {
    namespace fs = std::filesystem;

    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    std::string read(const fs::path& path) {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), {}};
    }

    std::shared_ptr<const SondeFullData> point(int index) {
        SondeFullData data;
        data.serial = "RS41-fixture";
        data.lat = 50.0f + index;
        data.lon = 14.0f;
        data.alt = 280.0f;
        data.auxData = "POINT-" + std::to_string(index);
        data.time = 1700000000 + index;
        return std::make_shared<const SondeFullData>(std::move(data));
    }
}

int main() {
    const auto directory = fs::current_path() /
        ("sonde-log-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    check(fs::create_directory(directory), "Could not create the output fixture");
    const auto track = directory / "track.gpx";
    const auto first = directory / "old.csv";
    const auto second = directory / "new.csv";

    auto log = std::make_shared<SondeLog>();
    check(log->setFile(SondeLog::GPX, track.string()) != 0, "GPX request was rejected");
    check(log->setFile(SondeLog::PTU, first.string()) != 0, "First PTU request was rejected");
    log->append(point(1), 1);
    check(log->setFile(SondeLog::PTU, second.string()) != 0, "PTU replacement was rejected");
    log->append(point(2), 2);
    const auto invalid = log->setFile(SondeLog::PTU, (directory / "missing-dir" / "bad.csv").string());
    check(invalid != 0, "The failing file request was rejected by the queue");
    log->append(point(3), 2);
    log->retire();
    log->waitRetired();

    SondeLog::FileResult result;
    check(log->tryTakeResult(SondeLog::PTU, result) && result.request == invalid && !result.open,
          "A failed reopen did not replace the stale success result");
    const auto oldCsv = read(first);
    const auto newCsv = read(second);
    check(oldCsv.find("POINT-1") != std::string::npos && oldCsv.find("POINT-2") == std::string::npos &&
          newCsv.find("POINT-1") == std::string::npos && newCsv.find("POINT-2") != std::string::npos &&
          newCsv.find("POINT-3") == std::string::npos, "Points crossed a file-change boundary");
    const auto gpx = read(track);
    const auto oldTrack = gpx.find("<trk>");
    check(oldTrack != std::string::npos && gpx.find("<trk>", oldTrack + 1) != std::string::npos &&
          gpx.find("53.000000") != std::string::npos && gpx.rfind("</gpx>") != std::string::npos,
          "GPX did not preserve the accepted points and track boundary on retirement");

    fs::remove(track);
    fs::remove(first);
    fs::remove(second);
    fs::remove(directory);
}
