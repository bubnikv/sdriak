#include "spectran_session.h"

#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>
#include <utils/first_iq_timeout.h>
#include <utils/optionlist.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

SDRPP_MOD_INFO{
    /* Name:            */ "spectran_source",
    /* Description:     */ "Spectran source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {
    std::weak_ptr<spectran::Session> activeSession;

    std::string formatRate(double hz) {
        char text[64];
        if (hz >= 1e6) { std::snprintf(text, sizeof text, "%.1f MHz", hz / 1e6); }
        else { std::snprintf(text, sizeof text, "%.1f kHz", hz / 1e3); }
        return text;
    }
}

class SpectranSourceModule : public ModuleManager::Instance {
public:
    explicit SpectranSourceModule(std::string name) : name(std::move(name)) {
        session = spectran::Session::open(stream, spectran::openRtsaBackend, sources::kFirstIqTimeout);
        activeSession = session;
        discover(config.read().value("device", std::string()), true);

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = stop;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = stream.get();
        sigpath::sourceManager.registerSource("Spectran", &handler, serverTick);
    }

    ~SpectranSourceModule() {
        if (requested && !headless) { sources::playbackSession().stop(); }
        session->retire();
        sigpath::sourceManager.unregisterSource("Spectran");
    }

    void postInit() override {}
    void enable() override { enabled = true; }
    void disable() override {
        if (requested) {
            if (headless) { stop(this); }
            else { sources::playbackSession().stop(); }
        }
        enabled = false;
    }
    bool isEnabled() override { return enabled; }

private:
    static void menuSelected(void* ctx) {
        auto& source = *static_cast<SpectranSourceModule*>(ctx);
        source.applySampleRate(true);
    }

    static void start(void* ctx) {
        auto& source = *static_cast<SpectranSourceModule*>(ctx);
        if (source.requested) { return; }
        source.requested = true;
        source.status = "Starting Spectran...";
        if (!source.headless) { sources::playbackSession().defer(); }
    }

    static void stop(void* ctx) {
        auto& source = *static_cast<SpectranSourceModule*>(ctx);
        if (!source.requested) { return; }
        source.session->stop();
        source.requested = false;
        source.streaming = false;
        source.playback = 0;
        source.status = "Stopped";
    }

    static void tune(double freq, void* ctx) {
        if (std::isfinite(freq)) { static_cast<SpectranSourceModule*>(ctx)->frequency = freq; }
    }

    static void uiTick(void* ctx) { static_cast<SpectranSourceModule*>(ctx)->service(); }
    static SourceManager::ServerUpdate serverTick(void* ctx) {
        auto& source = *static_cast<SpectranSourceModule*>(ctx);
        const auto discovery = source.discovery;
        // The menu prints the status line, so any change invalidates it.
        const auto status = source.status;
        if (!source.service()) { return {source.status}; }
        return {{}, discovery != source.discovery || status != source.status};
    }

    void discover(std::string preferred, bool rescan, bool save = false) {
        preferredDevice = preferred;
        saveDevice = save;
        discovery = session->discover(std::move(preferred), rescan);
        status = rescan ? "Scanning for Spectran devices..." : "Reading Spectran sample rates...";
    }

    void applyCatalogue(spectran::Session::Catalogue catalogue) {
        discovery = 0;
        const auto previous = selected;
        const auto previousRate = rate;
        devices.clear();
        rates.clear();
        for (const auto& device : catalogue.devices) {
            if (!devices.keyExists(device.label) && !devices.valueExists(device.serial)) {
                devices.define(device.label, device.serial);
            }
        }
        selected.clear();
        rate.reset();
        deviceId = 0;
        rateId = 0;
        if (catalogue.selected) {
            const auto& device = catalogue.devices[*catalogue.selected];
            if (devices.keyExists(device.label)) {
                selected = device.label;
                deviceId = devices.keyId(selected);
            }
        }

        if (previous != selected) {
            settings = {};
            reference = {};
        }
        for (const auto& choice : catalogue.rates) {
            const auto label = formatRate(choice.hz()) + " (" + formatRate(choice.clockHz) + " / " + std::to_string(choice.divisor) + ")";
            rates.define(label, choice);
        }
        if (!selected.empty() && !rates.empty()) {
            if (previous == selected && previousRate && rates.valueExists(*previousRate)) { rateId = rates.valueId(*previousRate); }
            rate = rates.value(rateId);
            preferredDevice = selected;
            if (saveDevice) { config.edit().set("device", selected); }
            applySampleRate();
        }

        discoveryError = std::move(catalogue.error);
        if (!discoveryError.empty()) { status = discoveryError; }
        else { status = rate ? "Ready" : "No Spectran devices found"; }
    }

    void applySampleRate(bool force = false) {
        const double value = rate ? rate->hz() : 1e6;
        if (force || value != appliedRate) {
            core::setInputSampleRate(value);
            appliedRate = value;
        }
    }

    bool service() {
        if (auto catalogue = session->takeCatalogue(); catalogue && catalogue->generation == discovery) {
            applyCatalogue(std::move(*catalogue));
            // The headless owner publishes the new rate after this tick.
            // Start the device on the next tick so IQ follows that metadata.
            return true;
        }
        if (!requested) { return true; }
        if (!enabled) { return fail("Spectran is disabled"); }
        if (discovery) { return true; }
        if (!playback) {
            if (!rate || selected.empty()) {
                return fail(discoveryError.empty() ? "Select a Spectran receiver before starting" : discoveryError);
            }
            settings.frequency = frequency.load();
            playback = session->play(devices.value(deviceId), *rate, settings);
            status = "Waiting for Spectran IQ...";
            return true;
        }
        if (auto state = session->takePlayback(); state && state->generation == playback) {
            if (!state->error.empty()) { return fail(std::move(state->error)); }
            reference = state->reference;
            settings.refLevel = std::clamp(settings.refLevel, reference.minimum, reference.maximum);
            if (state->streaming && !streaming) {
                streaming = true;
                status = "Streaming IQ";
                if (!headless) { sources::playbackSession().confirm(); }
            }
        }
        settings.frequency = frequency.load();
        session->update(settings);
        return true;
    }

    bool fail(std::string reason) {
        if (headless) { stop(this); }
        else { sources::playbackSession().fail(reason); }
        status = std::move(reason);
        flog::warn("Spectran '{}': {}", name, status);
        return false;
    }

    static void menuHandler(void* ctx) { static_cast<SpectranSourceModule*>(ctx)->drawMenu(); }

    void drawMenu() {
        // Use one set of flags for the entire draw, including the headless
        // SmGui record/replay path.
        const bool choosingDevice = requested || discovery;
        if (choosingDevice) { SmGui::BeginDisabled(); }

        SmGui::FillWidth();
        SmGui::ForceSync();
        int newDevice = deviceId;
        if (SmGui::Combo("##Spectran device", &newDevice, devices.txt)
            && newDevice >= 0 && newDevice < devices.size() && newDevice != deviceId) {
            discover(devices.key(newDevice), false, true);
        }

        int newRate = rateId;
        if (SmGui::Combo("##Spectran rate", &newRate, rates.txt) && newRate >= 0 && newRate < rates.size()) {
            rateId = newRate;
            rate = rates.value(rateId);
            applySampleRate();
        }

        SmGui::SameLine();
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (SmGui::Button("Refresh##Spectran")) { discover(preferredDevice, true); }
        if (choosingDevice) { SmGui::EndDisabled(); }

        SmGui::LeftLabel("USB Compression");
        SmGui::FillWidth();
        int compression = static_cast<int>(settings.compression);
        if (SmGui::Combo("##Spectran compression", &compression, "Auto\0Raw\0Compressed\0")
            && compression >= 0 && compression <= static_cast<int>(spectran::Compression::Compressed)) {
            settings.compression = static_cast<spectran::Compression>(compression);
        }

        SmGui::LeftLabel("AGC Mode");
        SmGui::FillWidth();
        int gain = static_cast<int>(settings.gainMode);
        if (SmGui::Combo("##Spectran AGC", &gain, "Off\0Peak\0Power\0")
            && gain >= 0 && gain <= static_cast<int>(spectran::GainMode::Power)) {
            settings.gainMode = static_cast<spectran::GainMode>(gain);
        }

        const bool automatic = settings.gainMode != spectran::GainMode::Off;
        if (automatic) { SmGui::BeginDisabled(); }
        SmGui::LeftLabel("Ref Level");
        SmGui::FillWidth();
        SmGui::SliderFloatWithSteps("##Spectran reference", &settings.refLevel, reference.minimum, reference.maximum,
                                    reference.step, SmGui::FMT_STR_FLOAT_DB_ONE_DECIMAL);
        if (automatic) { SmGui::EndDisabled(); }
        SmGui::Checkbox("Amp##Spectran", &settings.amp);
        SmGui::Checkbox("Preamp##Spectran", &settings.preamp);
        SmGui::Text(status.c_str());
    }

    const std::string name;
    const bool headless = core::args["server"].b();
    const std::shared_ptr<spectran::Session::Stream> stream = std::make_shared<spectran::Session::Stream>();
    std::shared_ptr<spectran::Session> session;
    SourceManager::SourceHandler handler{};
    std::atomic<double> frequency{100e6};
    bool enabled = true;
    bool requested = false;
    bool streaming = false;
    bool saveDevice = false;
    uint64_t discovery = 0;
    uint64_t playback = 0;
    std::string status;
    std::string discoveryError;
    std::string preferredDevice;
    std::string selected;
    int deviceId = 0;
    int rateId = 0;
    OptionList<std::string, std::wstring> devices;
    OptionList<std::string, spectran::Rate> rates;
    std::optional<spectran::Rate> rate;
    double appliedRate = 0.0;
    spectran::Settings settings;
    spectran::RefBounds reference;
};

MOD_EXPORT void _INIT_() {
    json def = json::object();
    def["devices"] = json::object();
    def["device"] = "";
    config.setPath(core::args["root"].s() + "/spectran_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SpectranSourceModule(std::move(name));
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete static_cast<SpectranSourceModule*>(instance);
}

MOD_EXPORT void _END_() {
    if (const auto session = activeSession.lock()) { session->retire(); }
    // Stop the device and shut the SDK down before the process exits.
    spectran::Session::waitForShutdown();
    config.shutdown();
}
