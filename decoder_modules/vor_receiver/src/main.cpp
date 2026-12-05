#include <imgui.h>
#include <config.h>
#include <core.h>
#include <gui/style.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>
#include <module.h>
#include <utils/latest_value.h>
#include "vor_decoder.h"
#include <memory>

SDRPP_MOD_INFO{
    /* Name:            */ "vor_receiver",
    /* Description:     */ "VOR Receiver for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ -1
};

ConfigManager config;

#define INPUT_SAMPLE_RATE VOR_IN_SR

class VORReceiverModule : public ModuleManager::Instance {
public:
    VORReceiverModule(std::string name) {
        this->name = name;

        // TODO: Load config

        vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, 0, INPUT_SAMPLE_RATE, INPUT_SAMPLE_RATE, INPUT_SAMPLE_RATE, INPUT_SAMPLE_RATE, true);
        decoder = std::make_unique<vor::Decoder>(vfo->output, 1);
        decoder->onBearing.bind(&VORReceiverModule::onBearing, this);

        decoder->start();

        gui::menu.registerEntry(name, menuHandler, this, this);
    }

    ~VORReceiverModule() {
        disable();
        gui::menu.removeEntry(name);
    }

    void postInit() {}

    void enable() {
        if (enabled) { return; }
        vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, 0, INPUT_SAMPLE_RATE, INPUT_SAMPLE_RATE, INPUT_SAMPLE_RATE, INPUT_SAMPLE_RATE, true);

        decoder->setInput(vfo->output);

        decoder->start();

        enabled = true;
    }

    void disable() {
        if (!enabled) { return; }
        decoder->stop();

        sigpath::vfoManager.deleteVFO(vfo);
        vfo = nullptr;
        pendingBearing.clear();
        displayedBearing = {};
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    static void menuHandler(void* ctx) {
        VORReceiverModule* _this = (VORReceiverModule*)ctx;

        _this->pendingBearing.tryTake(_this->displayedBearing);
        const auto reading = _this->displayedBearing;

        if (!_this->enabled) { style::beginDisabled(); }

        ImGui::Text("Bearing: %f°", reading.bearing);
        ImGui::Text("Quality: %0.1f%%", reading.quality);

        if (!_this->enabled) { style::endDisabled(); }
    }

    void onBearing(float nbearing, float nquality) {
        pendingBearing.publish({180.0f * nbearing / FL_M_PI, nquality * 100.0f});
    }

    std::string name;
    bool enabled = true;

    // DSP Chain
    VFOManager::VFO* vfo;
    std::unique_ptr<vor::Decoder> decoder;

    struct Bearing {
        float bearing = 0.0f;
        float quality = 0.0f;
    };
    LatestValue<Bearing> pendingBearing;
    Bearing displayedBearing;
};

MOD_EXPORT void _INIT_() {
    // Create default recording directory
    std::string root = (std::string)core::args["root"];
    json def = json({});
    config.setPath(root + "/vor_receiver_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new VORReceiverModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (VORReceiverModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
