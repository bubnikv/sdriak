#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "recording_loader.h"
#include "flacreader.h"
#include "wavreader.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <utility>

namespace {
    // Each supported sample format is little-endian.
    float convU8(const uint8_t* p) {
        return (static_cast<float>(p[0]) - 127.5f) * (1.0f / 127.5f);
    }

    float convI16(const uint8_t* p) {
        int16_t value;
        memcpy(&value, p, sizeof(value));
        return static_cast<float>(value) * (1.0f / 32768.0f);
    }

    float convI24(const uint8_t* p) {
        int32_t value = static_cast<int32_t>(static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16)) << 8) >> 8;
        return static_cast<float>(value) * (1.0f / 8388608.0f);
    }

    float convI32(const uint8_t* p) {
        int32_t value;
        memcpy(&value, p, sizeof(value));
        return static_cast<float>(value * (1.0 / 2147483648.0));
    }

    float convF32(const uint8_t* p) {
        float value;
        memcpy(&value, p, sizeof(value));
        return value;
    }

    float convF64(const uint8_t* p) {
        double value;
        memcpy(&value, p, sizeof(value));
        return static_cast<float>(value);
    }

    PreparedRecording::SampleConverter sampleConverter(WAVE_FORMAT format, int bitDepth) {
        if (format == WAVE_FORMAT::PCM) {
            switch (bitDepth) {
                case 8:  return convU8;
                case 16: return convI16;
                case 24: return convI24;
                case 32: return convI32;
            }
        }
        else if (format == WAVE_FORMAT::IEEE_FLOAT) {
            switch (bitDepth) {
                case 32: return convF32;
                case 64: return convF64;
            }
        }
        return nullptr;
    }

    std::unique_ptr<SampleReader> openReader(const std::string& path) {
        char magic[4];
        if (!std::ifstream(path, std::ios::binary).read(magic, sizeof(magic))) {
            throw std::runtime_error("Could not read recording header");
        }
        if (!memcmp(magic, "fLaC", 4)) { return std::make_unique<FlacReader>(path); }
        if (!memcmp(magic, "RIFF", 4) || !memcmp(magic, "RF64", 4)) { return std::make_unique<WavReader>(path); }
        throw std::runtime_error("Unsupported file format (expected WAV or FLAC)");
    }

    double recordingFrequency(const std::string& path) {
        // SDR++ and SDR# use Hz, HDSDR uses kHz, and SDR Console uses MHz.
        const std::regex expr("([0-9]+(\\.[0-9]+)?)(G|M|k)?Hz");
        const std::string filename = std::filesystem::path(path).filename().string();
        std::smatch matches;
        if (!std::regex_search(filename, matches, expr)) { return 0; }
        const double frequency = std::atof(matches[1].str().c_str());
        const std::string unit = matches[3].str();
        if (unit == "G") { return frequency * 1e9; }
        if (unit == "M") { return frequency * 1e6; }
        if (unit == "k") { return frequency * 1e3; }
        return frequency;
    }
}

PreparedRecording prepareRecording(const std::string& path) {
    PreparedRecording recording;
    recording.reader = openReader(path);
    auto& reader = *recording.reader;
    if (!reader.isValid()) { throw std::runtime_error("Invalid or damaged file"); }

    recording.sampleRate = reader.getSampleRate();
    if (recording.sampleRate == 0) { throw std::runtime_error("Sample rate may not be zero"); }
    const auto bitDepth = reader.getBitDepth();
    recording.convert = sampleConverter(reader.getFormat(), bitDepth);
    if (!recording.convert) {
        throw std::runtime_error(std::string("Unsupported sample format: ") + reader.getFormatName() +
                                 ", " + std::to_string(bitDepth) + " bit");
    }

    const auto frames = reader.getSampleCount();
    if (frames == 0) { throw std::runtime_error("File contains no samples"); }
    recording.channels = reader.getChannelCount();
    recording.blockAlign = reader.getBlockAlign();
    recording.bytesPerChannel = bitDepth / 8;
    if (recording.channels < 1 || recording.blockAlign < recording.channels * recording.bytesPerChannel) {
        throw std::runtime_error("Invalid channel layout");
    }

    std::vector<uint8_t> firstFrame(recording.blockAlign);
    if (reader.readSamples(firstFrame.data(), firstFrame.size()) != firstFrame.size()) {
        throw std::runtime_error("Could not read samples from recording");
    }
    reader.rewind();
    recording.centerFrequency = recordingFrequency(path);

    const uint64_t seconds = frames / recording.sampleRate;
    char description[128];
    snprintf(description, sizeof(description), "%s %u bit, %u ch, %.6g MS/s, %02u:%02u:%02u",
             reader.getFormatName(), static_cast<unsigned>(bitDepth), static_cast<unsigned>(recording.channels),
             recording.sampleRate / 1e6, static_cast<unsigned>(seconds / 3600),
             static_cast<unsigned>((seconds / 60) % 60), static_cast<unsigned>(seconds % 60));
    recording.description = description;
    return recording;
}

RecordingLoader::RecordingLoader(PreparedRecording (*prepare)(const std::string&))
    : m_prepare(prepare), m_worker(&RecordingLoader::run, this) {}

RecordingLoader::~RecordingLoader() {
    {
        std::lock_guard lock(m_mutex);
        m_stopping = true;
    }
    m_workReady.notify_one();
    m_worker.join();
}

RecordingLoader::Request RecordingLoader::submit(std::string path) {
    Request id;
    {
        std::lock_guard lock(m_mutex);
        id = ++m_current;
        m_next = Job{id, std::move(path)};
    }
    m_workReady.notify_one();
    return id;
}

void RecordingLoader::cancel() {
    {
        std::lock_guard lock(m_mutex);
        ++m_current;
        m_next.reset();
    }
    m_workReady.notify_one();
}

std::optional<RecordingLoader::Result> RecordingLoader::take(Request request) {
    std::unique_lock lock(m_mutex, std::try_to_lock);
    if (!lock || request != m_current || request != m_resultId) { return std::nullopt; }
    return std::exchange(m_result, std::nullopt);
}

void RecordingLoader::retire(std::unique_ptr<SampleReader> reader) {
    if (!reader) { return; }
    {
        std::lock_guard lock(m_mutex);
        m_retired.push_back(std::move(reader));
    }
    m_workReady.notify_one();
}

void RecordingLoader::run() {
    for (;;) {
        std::optional<Job> job;
        {
            std::vector<std::unique_ptr<SampleReader>> retired;
            std::optional<Result> stale;
            {
                std::unique_lock lock(m_mutex);
                m_workReady.wait(lock, [this] {
                    return m_stopping || m_next || !m_retired.empty() || (m_result && m_resultId != m_current);
                });
                if (m_stopping) { return; }
                job = std::exchange(m_next, std::nullopt);
                retired.swap(m_retired);
                if (m_resultId != m_current) { stale = std::exchange(m_result, std::nullopt); }
            }
            // Destruction can close a filesystem handle. Do it on this
            // worker after releasing the lock shared with the UI.
        }
        if (!job) { continue; }

        Result result;
        try { result.recording = m_prepare(job->path); }
        catch (const std::exception& e) { result.error = e.what(); }
        catch (...) { result.error = "Could not prepare recording"; }

        std::lock_guard lock(m_mutex);
        if (job->id == m_current) {
            m_result = std::move(result);
            m_resultId = job->id;
        }
    }
}
