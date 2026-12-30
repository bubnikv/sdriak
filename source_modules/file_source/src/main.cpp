/*
 * Adapted from the SDRPP distribution (https://github.com/qrp73/SDRPP).
 * Copyright (c) 2023 qrp73.
 * Modified for SDRIAK, 2026.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 */
#define NOMINMAX
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <signal_path/signal_path.h>
#include <signal_path/playback_session.h>
#include <gui/ui_dispatcher.h>
#include <core.h>
#include <gui/widgets/file_select.h>
#include <gui/tuner.h>
#include <algorithm>
#include <utility>

#include "recording_loader.h"

SDRPP_MOD_INFO{
    /* Name:            */ "file_source",
    /* Description:     */ "Wav file source module for SDRIAK",
    /* Author:          */ "Ryzerth, qrp73",
    /* Version:         */ 0, 1, 2,
    /* Max instances    */ 1
};

ConfigManager config;

static RecordingLoader& recordingLoader() {
    // The module remains loaded after instance removal. The process owns this
    // worker so removing the source never waits for a filesystem operation.
    static auto* const loader = new RecordingLoader;
    return *loader;
}

class FileSourceModule : public ModuleManager::Instance {
public:
    FileSourceModule(std::string name) : fileSelect("", { "IQ Recordings (*.wav *.flac)", "*.wav *.flac", "All Files", "*" }) {
        this->name = name;

        if (core::args["server"].b()) { return; }

        fileSelect.setPathAsync(config.read().value("path", std::string()));
        pickerGeneration = gui::uiDispatcher().generation();

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = &stream;
        handler.info.sourceInterface = SourceManager::SourceInterface::File;
        sigpath::sourceManager.registerSource("File", &handler);
    }

    ~FileSourceModule() {
        if (core::args["server"].b()) { return; }
        stop(this);
        cancelLoad();
        retireRecording();
        sigpath::sourceManager.unregisterSource("File");
    }

    void postInit() {}

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    static void menuSelected(void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate);
        tuner::tune(tuner::TUNER_MODE_IQ_ONLY, "", _this->centerFreq);
        sigpath::iqFrontEnd.setBuffering(false);
        gui::waterfall.centerFrequencyLocked = true;
        sources::playbackSession().playLocked = !_this->recording.reader;
        flog::info("FileSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;
        _this->cancelLoad();
        _this->playRequested = false;
        sigpath::iqFrontEnd.setBuffering(true);
        gui::waterfall.centerFrequencyLocked = false;
        sources::playbackSession().playLocked = false;
        flog::info("FileSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;
        // Autostart and rigctl can request Play before validation finishes.
        _this->refreshSelection();
        _this->playRequested = true;
        sources::playbackSession().defer();
    }

    void startPlayback() {
        playRequested = false;
        if (running) { return; }
        workerThread = std::thread(worker, this);
        running = true;
        flog::info("FileSourceModule '{0}': Start!", name);
    }

    static void stop(void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;
        _this->playRequested = false;
        if (!_this->running) { return; }
        _this->stream.stopWriter();
        _this->workerThread.join();
        _this->stream.clearWriteStop();
        _this->running = false;
        _this->rewindOnStart = true;
        flog::info("FileSourceModule '{0}': Stop!", _this->name);
    }

    static void tune(double freq, void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;
        flog::info("FileSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;

        if (_this->running) { style::beginDisabled(); }
        _this->fileSelect.render("##file_source_" + _this->name);
        if (_this->running) { style::endDisabled(); }

        _this->updateSelection();
        if (_this->load || _this->fileSelect.isValidatingPath()) {
            ImGui::TextDisabled("Opening recording...");
        }
        else if (!_this->loadError.empty()) {
            ImGui::TextWrapped("%s", _this->loadError.c_str());
        }
        else if (_this->recording.reader) {
            ImGui::TextDisabled("%s", _this->recording.description.c_str());
        }
    }

    static void uiTick(void* ctx) {
        auto& source = *static_cast<FileSourceModule*>(ctx);
        if (source.running) { return; }

        source.refreshSelection();
        if (source.load) {
            if (auto result = recordingLoader().take(*source.load)) {
                source.load.reset();
                source.applyRecording(std::move(*result));
            }
        }

        sources::playbackSession().playLocked = !source.recording.reader;
        if (source.playRequested && !source.load && !source.fileSelect.isValidatingPath()) {
            if (source.recording.reader) {
                try {
                    source.startPlayback();
                    sources::playbackSession().confirm();
                }
                catch (const std::exception& e) { sources::playbackSession().fail(e.what()); }
            }
            else {
                sources::playbackSession().fail(source.loadError.empty()
                    ? "Select a valid IQ recording before starting" : source.loadError);
            }
        }
    }

    void refreshSelection() {
        const auto generation = gui::uiDispatcher().generation();
        if (pickerGeneration != generation) {
            pickerGeneration = generation;
            cancelLoad();
            if (!fileSelect.pathIsValid()) { fileSelect.setPathAsync(fileSelect.path); }
        }
        fileSelect.poll();
        updateSelection();
    }

    void updateSelection() {
        if (running) { return; }
        const auto revision = fileSelect.pathRevision();
        if (selectionRevision != revision) {
            selectionRevision = revision;
            cancelLoad();
            retireRecording();
            loadError.clear();
            sources::playbackSession().playLocked = true;
        }
        if (!recording.reader && !load && loadError.empty() && fileSelect.pathIsValid()) {
            try {
                const auto& path = fileSelect.path;
                load = recordingLoader().submit(path.find("%ROOT%") == std::string::npos
                    ? path : fileSelect.expandString(path));
            }
            catch (const std::exception& e) {
                loadError = e.what();
            }
        }
    }

    void applyRecording(RecordingLoader::Result result) {
        if (result.recording.reader) {
            try {
                if (sampleRate != result.recording.sampleRate) {
                    core::setInputSampleRate(result.recording.sampleRate);
                }
                tuner::tune(tuner::TUNER_MODE_IQ_ONLY, "", result.recording.centerFrequency);
                sampleRate = result.recording.sampleRate;
                centerFreq = result.recording.centerFrequency;
                recording = std::move(result.recording);
                rewindOnStart = false;
            }
            catch (const std::exception& e) {
                recordingLoader().retire(std::move(result.recording.reader));
                result.error = e.what();
            }
        }
        loadError = std::move(result.error);
        if (!loadError.empty()) { flog::error("File Source: {}", loadError); }
        config.edit().set("path", fileSelect.path);
    }

    void cancelLoad() {
        if (!load) { return; }
        recordingLoader().cancel();
        load.reset();
    }

    void retireRecording() {
        if (recording.reader) { recordingLoader().retire(std::move(recording.reader)); }
        recording = {};
    }

    static void worker(void* ctx) {
        FileSourceModule* _this = (FileSourceModule*)ctx;
        const auto& recording = _this->recording;
        SampleReader& reader = *recording.reader;
        if (_this->rewindOnStart) { reader.rewind(); }
        int blockSize = dsp::sourceBlockSize(recording.sampleRate, _this->stream);
        const int channels = recording.channels;
        const int blockAlign = recording.blockAlign;
        const int bytesPerChan = recording.bytesPerChannel;

        // Cap the input buffer at 16 MB: a corrupt header could otherwise
        // declare sizes whose bad_alloc, thrown on this thread, would
        // terminate the app
        blockSize = std::clamp(blockSize, 1, std::max(1, (int)(16777216 / blockAlign)));

        const auto conv = recording.convert;

        // Stereo float32 is already the stream's format, read it in directly
        const bool direct = reader.getFormat() == WAVE_FORMAT::IEEE_FLOAT && bytesPerChan == sizeof(float)
                         && channels == 2 && blockAlign == sizeof(dsp::complex_t);
        auto inBuf = direct ? nullptr : std::make_unique<uint8_t[]>((size_t)blockSize * blockAlign);

        while (true) {
            // swap() exchanges writeBuf/readBuf, so re-fetch it every block
            void* readDst = direct ? (void*)_this->stream.writeBuf : (void*)inBuf.get();
            size_t read = reader.readSamples(readDst, (size_t)blockSize * blockAlign);
            if (read < (size_t)blockAlign) {
                // End of file, loop back to the start
                reader.rewind();
                read = reader.readSamples(readDst, (size_t)blockSize * blockAlign);
                if (read < (size_t)blockAlign) { break; }
            }
            int frames = read / blockAlign;
            if (!direct) {
                const uint8_t* src = inBuf.get();
                dsp::complex_t* dst = _this->stream.writeBuf;
                for (int i = 0; i < frames; i++) {
                    // Mono plays as I=Q; extra channels beyond 2 are ignored
                    float ival = conv(src);
                    dst[i].re = ival;
                    dst[i].im = (channels >= 2) ? conv(src + bytesPerChan) : ival;
                    src += blockAlign;
                }
            }
            if (!_this->stream.swap(frames)) { break; }
        }
    }

    FileSelect fileSelect;
    std::string name;
    dsp::stream<dsp::complex_t> stream;
    SourceManager::SourceHandler handler;
    PreparedRecording recording;
    std::optional<RecordingLoader::Request> load;
    uint64_t selectionRevision = 0;
    uint64_t pickerGeneration = 0;
    std::string loadError;
    bool playRequested = false;
    bool rewindOnStart = false;
    bool running = false;
    bool enabled = true;
    uint32_t sampleRate = 1000000;
    std::thread workerThread;

    double centerFreq = 100000000;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["path"] = "";
    config.setPath(core::args["root"].s() + "/file_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT void* _CREATE_INSTANCE_(std::string name) {
    return new FileSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (FileSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
