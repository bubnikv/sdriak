#include <server.h>
#include <signal_path/source.h>
#include <utils/flog.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/main_window.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#ifdef __ANDROID__
#include <android_backend.h>
#endif

SourceManager::SourceManager() {
}

void SourceManager::registerSource(std::string name, SourceHandler* handler) {
    registerSource(std::move(name), handler, nullptr);
}

void SourceManager::registerSource(std::string name, SourceHandler* handler, ServerUpdate (*serverTick)(void*)) {
    if (sources.find(name) != sources.end()) {
        flog::error("Tried to register new source with existing name: {0}", name);
        return;
    }
    sources[name] = handler;
    if (serverTick) { serverTicks.emplace(handler, serverTick); }
    onSourceRegistered.emit(name);
}

void SourceManager::unregisterSource(std::string name) {
    if (sources.find(name) == sources.end()) {
        flog::error("Tried to unregister non existent source: {0}", name);
        return;
    }
    onSourceUnregister.emit(name);
    if (name == selectedName) {
        if (selectedHandler != NULL) {
            sources[selectedName]->deselectHandler(sources[selectedName]->ctx);
        }
        sigpath::iqFrontEnd.setInput(&nullSource);
        selectedHandler = NULL;
    }
    serverTicks.erase(sources[name]);
    sources.erase(name);
    onSourceUnregistered.emit(name);
}

std::vector<std::string> SourceManager::getSourceNames() {
    std::vector<std::string> names;
    for (auto const& [name, src] : sources) { names.push_back(name); }
    return names;
}

const SourceManager::SourceInfo* SourceManager::getSourceInfo(const std::string& name) const {
    auto it = sources.find(name);
    return it == sources.end() ? nullptr : &it->second->info;
}

void SourceManager::selectSource(std::string name) {
    if (sources.find(name) == sources.end()) {
        flog::error("Tried to select non existent source: {0}", name);
        return;
    }
    if (selectedHandler == sources[name]) { return; }
    if (!core::args["server"].b()) {
        if (gui::mainWindow.playbackRequested()) { gui::mainWindow.setPlayState(false); }
        gui::mainWindow.clearPlaybackFailure();
    }
    if (selectedHandler != NULL) {
        sources[selectedName]->deselectHandler(sources[selectedName]->ctx);
    }
    selectedHandler = sources[name];
    selectedHandler->selectHandler(selectedHandler->ctx);
    selectedName = name;
    if (core::args["server"].b()) {
        server::setInput(selectedHandler->stream);
    }
    else {
        sigpath::iqFrontEnd.setInput(selectedHandler->stream);
    }
    // Set server input here
}

void SourceManager::showSelectedMenu() {
    if (selectedHandler == NULL) {
        return;
    }
    selectedHandler->menuHandler(selectedHandler->ctx);
}

const char* SourceManager::applyStartupControl(const std::string& id, const source_controls::Value& value) {
    if (!selectedHandler || !selectedHandler->applyStartupControl) { return "The selected source has no startup controls"; }
    return selectedHandler->applyStartupControl(id, value, selectedHandler->ctx);
}

std::string SourceManager::runStartupAction(const std::string& id) {
    if (!selectedHandler || !selectedHandler->runStartupAction) { return "The selected source has no startup actions"; }
    return selectedHandler->runStartupAction(id, selectedHandler->ctx);
}

void SourceManager::start() {
    if (selectedHandler == NULL) {
        return;
    }
    selectedHandler->startHandler(selectedHandler->ctx);
#ifdef __ANDROID__
    backend::startSleepTimer();
#endif
}

void SourceManager::stop() {
    if (selectedHandler == NULL) {
        return;
    }
    selectedHandler->stopHandler(selectedHandler->ctx);
#ifdef __ANDROID__
    backend::stopSleepTimer();
#endif
}

void SourceManager::tune(double freq) {
    applyTuning(freq, true);
}

void SourceManager::applyTuning(double freq, bool tuneRadio) {
    if (selectedHandler == NULL) {
        return;
    }
    const auto adapter = std::atomic_load(&panadapter);
    const double radioFrequency = freq + tuneOffset;
    selectedHandler->tuneHandler(std::abs(adapter ? adapter->ifFrequency : radioFrequency), selectedHandler->ctx);
    onRetune.emit(radioFrequency);
    if (tuneRadio && adapter && adapter->tuneRadio) { adapter->tuneRadio(radioFrequency); }
    if (tuneRadio) { currentFreq = freq; }
}

bool SourceManager::reportCenterFrequency(double hardwareFrequency) {
    if (!selectedHandler || std::atomic_load(&panadapter)) { return true; }
    return reportTuningFrequency(hardwareFrequency);
}

void SourceManager::reportPanadapterFrequency(double radioFrequency) {
    if (!selectedHandler || !std::atomic_load(&panadapter)) { return; }
    reportTuningFrequency(radioFrequency);
}

bool SourceManager::reportTuningFrequency(double hardwareFrequency) {
    const bool headless = core::args["server"].b();
    if (!headless && (gui::waterfall.centerFreqMoved || gui::freqSelect.frequencyChanged)) { return false; }

    const double displayFrequency = std::max(0.0, hardwareFrequency - tuneOffset);
    if (displayFrequency >= double(std::numeric_limits<int64_t>::max())) { return true; }
    const bool changed = currentFreq != displayFrequency;
    currentFreq = displayFrequency;
    if (!headless && gui::waterfall.getCenterFrequency() != displayFrequency) {
        gui::waterfall.setCenterFrequency(displayFrequency);
        const auto vfo = gui::waterfall.vfos.find(gui::waterfall.selectedVFO);
        const double offset = vfo != gui::waterfall.vfos.end() && vfo->second ? vfo->second->generalOffset : 0.0;
        const double selectedFrequency = displayFrequency + offset;
        if (selectedFrequency < double(std::numeric_limits<int64_t>::max())) {
            gui::freqSelect.setFrequency(selectedFrequency);
        }
        core::configManager.edit().set("frequency", displayFrequency);
    }
    if (changed) { onRetune.emit(hardwareFrequency); }
    return true;
}

void SourceManager::uiTick() {
    if (selectedHandler == NULL || selectedHandler->uiTickHandler == nullptr) {
        return;
    }
    selectedHandler->uiTickHandler(selectedHandler->ctx);
}

SourceManager::ServerUpdate SourceManager::serverTick() {
    const auto tick = serverTicks.find(selectedHandler);
    return tick == serverTicks.end() ? ServerUpdate{} : tick->second(selectedHandler->ctx);
}

void SourceManager::setTuningOffset(double offset) {
    tuneOffset = offset;
    // The offset shifts the display<->hardware mapping, so the selector limit
    // must be recomputed against the new offset.
    applyTuningLimits();
    tune(currentFreq);
}

void SourceManager::setTuningLimits(double minFreq, double maxFreq) {
    tuningLimitEnabled = true;
    tuningLimitMin = minFreq;
    tuningLimitMax = maxFreq;
    applyTuningLimits();
}

void SourceManager::clearTuningLimits() {
    tuningLimitEnabled = false;
    applyTuningLimits();
}

void SourceManager::applyTuningLimits() {
    if (core::args["server"].b()) {
        // Headless server: there is no local frequency selector. Forward the
        // native-domain limit to the connected remote client, whose own
        // SourceManager applies its local tuning offset before constraining
        // its freqSelect.
        server::setTuningLimits(tuningLimitEnabled, tuningLimitMin, tuningLimitMax);
        return;
    }
    if (!tuningLimitEnabled) {
        gui::freqSelect.limitFreq = false;
        return;
    }
    // gui::freqSelect constrains the DISPLAY frequency, but sources express
    // their NATIVE hardware range. tune() computes hardware = display +
    // tuneOffset, so display = hardware - tuneOffset. Shift the native range
    // into the display domain. Floor at 0 because the display frequency can't
    // be negative (an upconverter offset would push the low end below zero).
    double dispMin = tuningLimitMin - tuneOffset;
    double dispMax = tuningLimitMax - tuneOffset;
    if (dispMin < 0.0) { dispMin = 0.0; }
    if (dispMax < 0.0) { dispMax = 0.0; }
    gui::freqSelect.minFreq = (uint64_t)dispMin;
    gui::freqSelect.maxFreq = (uint64_t)dispMax;
    gui::freqSelect.limitFreq = true;
}

void SourceManager::setTuningMode(TuningMode mode) {
    if (mode == PANADAPTER) {
        setPanadapter(ifFreq, {});
        return;
    }
    std::atomic_store(&panadapter, std::shared_ptr<const Panadapter>{});
    applyTuning(currentFreq, false);
}

void SourceManager::setPanadapter(double ifFrequency, std::function<void(double)> tuneRadio) {
    auto adapter = std::make_shared<const Panadapter>(Panadapter{ifFrequency, std::move(tuneRadio)});
    ifFreq = ifFrequency;
    std::atomic_store(&panadapter, std::move(adapter));
    applyTuning(currentFreq, false);
}

void SourceManager::setPanadapterTuneHandler(std::function<void(double)> tuneRadio) {
    if (auto adapter = std::atomic_load(&panadapter)) {
        auto updated = std::make_shared<const Panadapter>(Panadapter{adapter->ifFrequency, std::move(tuneRadio)});
        std::atomic_store(&panadapter, std::move(updated));
    }
}

void SourceManager::setPanadapterIF(double freq) {
    if (auto adapter = std::atomic_load(&panadapter)) { setPanadapter(freq, adapter->tuneRadio); }
    else { ifFreq = freq; }
}
