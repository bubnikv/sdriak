#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "recording_loader.h"
#include "test_support.h"
#include "wavreader.h"
#include <utils/wav.h>

#include <atomic>
#include <future>

namespace {
    using namespace std::chrono_literals;
    using test_support::expect;

    RecordingLoader::Result waitForResult(RecordingLoader& loader, RecordingLoader::Request request) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto result = loader.take(request)) { return std::move(*result); }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("recording worker did not publish a result");
    }

    void writeRecording(const std::string& path, wav::Format format) {
        wav::Writer writer(2, 48000, format, wav::SAMP_TYPE_INT16);
        expect(writer.open(path), "could not create sample recording");
        float samples[] = {0.5f, -0.5f, 0, 0};
        writer.write(samples, 2);
        writer.close();
    }

    struct BlockedRead {
        std::string path;
        std::promise<void> started;
        std::promise<void> release;
        std::promise<std::thread::id> staleClosed;
        std::promise<std::thread::id> acceptedClosed;
        std::atomic<bool> skippedPathOpened{false};
    };

    BlockedRead* blocked;

    class TrackedReader : public WavReader {
    public:
        explicit TrackedReader(std::promise<std::thread::id>& closed)
            : WavReader(blocked->path), m_closed(closed) {}
        ~TrackedReader() override { m_closed.set_value(std::this_thread::get_id()); }
    private:
        std::promise<std::thread::id>& m_closed;
    };

    PreparedRecording simulateOpen(const std::string& path) {
        PreparedRecording result;
        if (path == "blocked") {
            blocked->started.set_value();
            if (blocked->release.get_future().wait_for(5s) != std::future_status::ready) {
                throw std::runtime_error("test did not release blocked read");
            }
            result.reader = std::make_unique<TrackedReader>(blocked->staleClosed);
        }
        else if (path == "latest") {
            result.reader = std::make_unique<TrackedReader>(blocked->acceptedClosed);
        }
        else {
            blocked->skippedPathOpened = true;
        }
        result.description = path;
        return result;
    }

    void checkSupersession(const std::string& path) {
        BlockedRead read;
        read.path = path;
        blocked = &read;
        RecordingLoader loader(simulateOpen);
        const auto first = loader.submit("blocked");
        expect(read.started.get_future().wait_for(5s) == std::future_status::ready, "first read did not start");

        loader.cancel();
        const auto second = loader.submit("superseded while waiting");
        const auto third = loader.submit("latest");
        expect(!loader.take(first) && !loader.take(second) && !loader.take(third), "blocked loader published a result");
        read.release.set_value();

        auto result = waitForResult(loader, third);
        expect(result.recording.description == "latest", "latest selection was lost");
        expect(!read.skippedPathOpened, "superseded waiting path was opened");
        expect(!loader.take(first) && !loader.take(second) && !loader.take(third), "stale or repeated result was delivered");
        auto staleClosed = read.staleClosed.get_future();
        expect(staleClosed.wait_for(5s) == std::future_status::ready &&
               staleClosed.get() != std::this_thread::get_id(), "stale reader closed on the caller thread");

        auto acceptedClosed = read.acceptedClosed.get_future();
        loader.retire(std::move(result.recording.reader));
        expect(acceptedClosed.wait_for(5s) == std::future_status::ready &&
               acceptedClosed.get() != std::this_thread::get_id(), "replaced reader closed on the caller thread");
    }

    void checkPreparedRecording(RecordingLoader& loader, const std::string& path, const char* format) {
        auto result = waitForResult(loader, loader.submit(path));
        auto& recording = result.recording;
        expect(recording.reader != nullptr && result.error.empty(), "valid recording failed to prepare");
        expect(recording.sampleRate == 48000 && recording.channels == 2 && recording.blockAlign == 4,
               "prepared recording has incorrect geometry");
        expect(recording.centerFrequency == 7100000 && recording.description.find(format) == 0,
               "prepared recording has incorrect metadata");
        uint8_t frame[4];
        expect(recording.reader->readSamples(frame, sizeof(frame)) == sizeof(frame) &&
               recording.convert(frame) > 0.49f && recording.convert(frame + 2) < -0.49f,
               "inspection consumed or changed the first frame");
        loader.retire(std::move(recording.reader));
    }
}

int main() {
    return test_support::run("file_source_loader_tests", [] {
        test_support::TemporaryDirectory temp("file-source-");
        const auto wavPath = (temp.path / "7.100MHz.wav").string();
        const auto rf64Path = (temp.path / "7100kHz.rf64").string();
        const auto flacPath = (temp.path / "7100000Hz.flac").string();
        const auto badPath = (temp.path / "bad.wav").string();
        writeRecording(wavPath, wav::FORMAT_WAV);
        writeRecording(rf64Path, wav::FORMAT_RF64);
        writeRecording(flacPath, wav::FORMAT_FLAC);
        test_support::writeFile(badPath, "not a recording");

        RecordingLoader loader;
        checkPreparedRecording(loader, wavPath, "PCM");
        checkPreparedRecording(loader, rf64Path, "PCM");
        checkPreparedRecording(loader, flacPath, "FLAC");
        auto bad = waitForResult(loader, loader.submit(badPath));
        expect(!bad.recording.reader && !bad.error.empty(), "invalid recording supplied a reader");
        checkSupersession(wavPath);
    });
}
