#include "hermes.h"
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>
#include <signal_path/playback_request.h>
#include <core.h>
#include <gui/style.h>
#include <config.h>
#include <gui/smgui.h>
#include <gui/widgets/stepped_slider.h>
#include <dsp/routing/stream_link.h>
#include <utils/optionlist.h>
#include <fmt/format.h>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "hermes_source",
    /* Description:     */ "Hermes Lite 2 source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 1,
    /* Max instances    */ 1
};

ConfigManager config;

class HermesSourceModule : public ModuleManager::Instance {
public:
    HermesSourceModule(std::string name) {
        this->name = name;

        // Define samplerates
        samplerates.define(48000, "48KHz", hermes::HL_SAMP_RATE_48KHZ);
        samplerates.define(96000, "96KHz", hermes::HL_SAMP_RATE_96KHZ);
        samplerates.define(192000, "192KHz", hermes::HL_SAMP_RATE_192KHZ);
        samplerates.define(384000, "384KHz", hermes::HL_SAMP_RATE_384KHZ);

        srId = samplerates.keyId(384000);

        lnk.init(NULL, &stream);

        sampleRate = 384000.0;

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = &stream;

        handler.info.sourceInterface = SourceManager::SourceInterface::LocalNetworkDevice;
        sigpath::sourceManager.registerSource("Hermes", &handler, serverTick);
    }

    ~HermesSourceModule() {
        stop(this);
        sigpath::sourceManager.unregisterSource("Hermes");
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

    // TODO: Implement select functions

private:
    void refresh() {
        devices.clear();
        auto devList = hermes::discover();
        for (auto& d : devList) {
            const std::string mac = fmt::format("{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}",
                                                d.mac[0], d.mac[1], d.mac[2], d.mac[3], d.mac[4], d.mac[5]);
            devices.define(mac, fmt::format("Hermes-Lite 2 [{}]", mac), d);
        }
    }

    void selectMac(std::string mac) {
        // If the device list is empty, don't select anything
        if (!devices.size()) {
            selectedMac.clear();
            return;
        }

        // If the mac doesn't exist, select the first available one instead
        if (!devices.keyExists(mac)) {
            selectMac(devices.key(0));
            return;
        }

        // Default config
        srId = samplerates.valueId(hermes::HL_SAMP_RATE_384KHZ);
        gain = 0;

        // Load config
        devId = devices.keyId(mac);
        selectedMac = mac;
        {
            auto configAccess = config.read();
            ConfigManager::ReadSection dev = configAccess.section("devices", selectedMac);
            int sr = 0;
            if (dev.tryGet("samplerate", sr) && samplerates.keyExists(sr)) { srId = samplerates.keyId(sr); }
            dev.tryGet("gain", gain);
        }

        // Update host samplerate
        sampleRate = samplerates.key(srId);
    }

    static void menuSelected(void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;

        if (_this->firstSelect) {
            _this->firstSelect = false;

            // Refresh
            _this->refresh();

            // Select device
            _this->selectedMac = config.read().value("device", std::string());
            _this->selectMac(_this->selectedMac);
        }

        core::setInputSampleRate(_this->sampleRate);
        flog::info("HermesSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;
        _this->closeDevice();
        _this->clearPlaybackError();
        flog::info("HermesSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;
        if (_this->playback.requested()) { return; }
        _this->clearPlaybackError();
        _this->playback.request();

        // The next tick reports a failure to start.
        if (_this->selectedMac.empty()) {
            _this->playbackError = "No Hermes device is selected";
            return;
        }
        try {
            _this->dev = hermes::open(_this->devices[_this->devId].addr);
        }
        catch (const std::exception& e) {
            _this->playbackError = e.what();
            return;
        }

        // TODO: STOP USING A LINK, FIND A BETTER WAY
        _this->lnk.setInput(&_this->dev->out);
        _this->lnk.start();
        _this->dev->start();

        // TODO: Check if the USB commands are accepted before start
        _this->dev->setSamplerate(_this->samplerates[_this->srId]);
        _this->dev->setFrequency(_this->freq);
        _this->dev->setGain(_this->gain);

        _this->playback.startedStreaming();
        flog::info("HermesSourceModule '{0}': Start!", _this->name);
    }

    static void stop(void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;
        if (!_this->playback.requested()) { return; }
        _this->closeDevice();
        flog::info("HermesSourceModule '{0}': Stop!", _this->name);
    }

    void closeDevice() {
        playback.stop();
        if (!dev) { return; }
        dev->stop();
        dev->close();
        lnk.stop();
        dev.reset();
    }

    void clearPlaybackError() {
        if (!playbackError.empty()) { playback.clearFailure(); }
        playbackError.clear();
    }

    bool failPlayback(std::string reason) {
        closeDevice();
        playbackError = std::move(reason);
        flog::error("Hermes: {}", playbackError);
        playback.reportFailure(playbackError);
        return false;
    }

    // False when the requested playback has just failed.
    bool serviceDevice() {
        if (!playback.requested()) { return true; }
        if (!dev) { return failPlayback(playbackError); }
        if (const char* reason = dev->failureReason()) { return failPlayback(reason); }
        if (dev->receivedIq()) { playback.receivedIq(); }
        if (playback.overdue()) { return failPlayback("The Hermes device did not send IQ"); }
        return true;
    }

    static void uiTick(void* ctx) {
        ((HermesSourceModule*)ctx)->serviceDevice();
    }

    static SourceManager::ServerUpdate serverTick(void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;
        // The menu shows the status, so a change of it invalidates the menu.
        const auto stage = _this->playback.stage();
        if (!_this->serviceDevice()) { return { _this->playbackError }; }
        return { {}, stage != _this->playback.stage() };
    }

    static void tune(double freq, void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;
        if (_this->dev) { _this->dev->setFrequency(freq); }
        _this->freq = freq;
        flog::info("HermesSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        HermesSourceModule* _this = (HermesSourceModule*)ctx;

        const bool running = _this->playback.requested();
        if (running) { SmGui::BeginDisabled(); }

        SmGui::FillWidth();
        SmGui::ForceSync();
        if (SmGui::Combo(CONCAT("##_hermes_dev_sel_", _this->name), &_this->devId, _this->devices.txt)) {
            _this->selectMac(_this->devices.key(_this->devId));
            core::setInputSampleRate(_this->sampleRate);
            if (!_this->selectedMac.empty()) {
                config.edit().set("device", _this->devices.key(_this->devId));
            }
        }

        if (SmGui::Combo(CONCAT("##_hermes_sr_sel_", _this->name), &_this->srId, _this->samplerates.txt)) {
            _this->sampleRate = _this->samplerates.key(_this->srId);
            core::setInputSampleRate(_this->sampleRate);
            if (!_this->selectedMac.empty()) {
                config.edit().section("devices", _this->selectedMac).set("samplerate", _this->samplerates.key(_this->srId));
            }
        }

        SmGui::SameLine();
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (SmGui::Button(CONCAT("Refresh##_hermes_refr_", _this->name))) {
            _this->refresh();
            std::string mac = config.read().value("device", std::string());
            _this->selectMac(mac);
            core::setInputSampleRate(_this->sampleRate);
        }

        if (running) { SmGui::EndDisabled(); }

        // TODO: Device parameters

        SmGui::LeftLabel("LNA Gain");
        SmGui::FillWidth();
        if (SmGui::SliderInt("##hermes_source_lna_gain", &_this->gain, 0, 60)) {
            if (_this->dev) { _this->dev->setGain(_this->gain); }
            if (!_this->selectedMac.empty()) {
                config.edit().section("devices", _this->selectedMac).set("gain", _this->gain);
            }
        }

        if (const char* status = _this->playback.status()) { SmGui::Text(status); }
        else if (!_this->playbackError.empty()) {
            SmGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), _this->playbackError.c_str());
        }
    }

    std::string name;
    bool enabled = true;
    dsp::stream<dsp::complex_t> stream;
    dsp::routing::StreamLink<dsp::complex_t> lnk;
    double sampleRate;
    SourceManager::SourceHandler handler;
    sources::PlaybackRequest playback;
    std::string playbackError;
    std::string selectedMac = "";

    OptionList<std::string, hermes::Info> devices;
    OptionList<int, hermes::HermesLiteSamplerate> samplerates;

    double freq = 0.0;
    int devId = 0;
    int srId = 0;
    int gain = 0;

    bool firstSelect = true;

    std::shared_ptr<hermes::Client> dev; // while playing
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["devices"] = json({});
    def["device"] = "";
    config.setPath(core::args["root"].s() + "/hermes_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new HermesSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (HermesSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
