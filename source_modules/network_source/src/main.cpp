#include "network_client.h"
#include <cstdio>
#include <algorithm>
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
#include <utils/optionlist.h>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "network_source",
    /* Description:     */ "UDP/TCP Source Module",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

using network_source::SampleType;

enum Protocol {
    PROTOCOL_TCP_CLIENT,
    PROTOCOL_UDP
};

class NetworkSourceModule : public ModuleManager::Instance {
public:
    NetworkSourceModule(std::string name) {
        this->name = name;

        samplerate = 1000000.0;

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = stream.get();

        // Define protocols
        protocols.define("TCP (Client)", PROTOCOL_TCP_CLIENT);
        protocols.define("UDP", PROTOCOL_UDP);

        // Define sample types
        sampleTypes.define("Int8", SampleType::Int8);
        sampleTypes.define("Int16", SampleType::Int16);
        sampleTypes.define("Int32", SampleType::Int32);
        sampleTypes.define("Float32", SampleType::Float32);

        // Load config
        {
            auto configAccess = config.read();
            ConfigManager::ReadSection inst = configAccess.section(name);
            if (inst.tryGet("samplerate", samplerate)) { tempSamplerate = samplerate; }
            std::string protoStr;
            if (inst.tryGet("protocol", protoStr) && protocols.keyExists(protoStr)) { proto = protocols.value(protocols.keyId(protoStr)); }
            std::string sampTypeStr;
            if (inst.tryGet("sampleType", sampTypeStr) && sampleTypes.keyExists(sampTypeStr)) { sampType = sampleTypes.value(sampleTypes.keyId(sampTypeStr)); }
            std::string hostStr;
            if (inst.tryGet("host", hostStr)) { std::snprintf(hostname, sizeof(hostname), "%s", hostStr.c_str()); }
            if (inst.tryGet("port", port)) { port = std::clamp<int>(port, 1, 65535); }
        }

        // Set menu IDs
        protoId = protocols.valueId(proto);
        sampTypeId = sampleTypes.valueId(sampType);

        handler.info.sourceInterface = SourceManager::SourceInterface::NetworkClient;
        sigpath::sourceManager.registerSource("Network", &handler, serverTick);
    }

    ~NetworkSourceModule() {
        stop(this);
        sigpath::sourceManager.unregisterSource("Network");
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
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;
        core::setInputSampleRate(_this->samplerate);
        flog::info("NetworkSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;
        _this->retireSession();
        _this->clearPlaybackError();
        flog::info("NetworkSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;
        if (_this->playback.requested()) { return; }
        _this->clearPlaybackError();
        _this->playback.request();
        try {
            _this->session = network_source::openSession(
                { _this->hostname, (uint16_t)_this->port, _this->proto == PROTOCOL_UDP, _this->sampType, (double)_this->samplerate },
                _this->stream);
        }
        catch (const std::exception& e) {
            _this->playbackError = e.what(); // reported by the next tick
        }
        flog::info("NetworkSourceModule '{0}': Start!", _this->name);
    }

    static void stop(void* ctx) {
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;
        if (!_this->playback.requested()) { return; }
        _this->retireSession();
        flog::info("NetworkSourceModule '{0}': Stop!", _this->name);
    }

    void retireSession() {
        client = nullptr;
        playback.stop();
        if (session) {
            session.reset(); // Cancels before waking a blocked IQ writer.
            stream->stopWriter();
        }
    }

    void clearPlaybackError() {
        if (!playbackError.empty()) { playback.clearFailure(); }
        playbackError.clear();
    }

    bool failPlayback(std::string reason) {
        retireSession();
        playbackError = std::move(reason);
        flog::error("Network source: {}", playbackError);
        playback.reportFailure(playbackError);
        return false;
    }

    // False when the requested playback has just failed.
    bool serviceSession() {
        if (!playback.requested()) { return true; }
        if (!session) { return failPlayback(playbackError); }
        if (const auto* error = session->error()) { return failPlayback(*error); }
        if (!client) {
            client = session->client();
            if (!client) { return true; }
            // The sender may be gone already.
            if (const auto* reason = client->failureReason()) { return failPlayback(reason); }
            // Playing once connected: the sender may start much later, so
            // there is no deadline for the first IQ.
            playback.startedStreaming();
            playback.receivedIq();
        }
        if (const auto* reason = client->failureReason()) { return failPlayback(reason); }
        return true;
    }

    const char* status() const {
        if (client && !client->receivedIq()) { return "Waiting for IQ..."; }
        return playback.status();
    }

    static void uiTick(void* ctx) {
        ((NetworkSourceModule*)ctx)->serviceSession();
    }

    static SourceManager::ServerUpdate serverTick(void* ctx) {
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;
        // The menu shows the status, so a change of it invalidates the menu.
        const char* shown = _this->shownStatus;
        if (!_this->serviceSession()) { return { _this->playbackError }; }
        _this->shownStatus = _this->status();
        return { {}, shown != _this->shownStatus };
    }

    static void tune(double freq, void* ctx) {
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;
        _this->freq = freq;
        flog::info("NetworkSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        NetworkSourceModule* _this = (NetworkSourceModule*)ctx;

        const bool running = _this->playback.requested();
        if (running) { SmGui::BeginDisabled(); }

        // Hostname and port field
        if (SmGui::InputText(("##network_source_host_" + _this->name).c_str(), _this->hostname, sizeof(_this->hostname))) {
            config.edit().section(_this->name).set("host", _this->hostname);
        }
        SmGui::SameLine();
        SmGui::FillWidth();
        if (SmGui::InputInt(("##network_source_port_" + _this->name).c_str(), &_this->port, 0, 0)) {
            _this->port = std::clamp<int>(_this->port, 1, 65535);
            config.edit().section(_this->name).set("port", _this->port);
        }

        // Mode protocol selector
        SmGui::LeftLabel("Protocol");
        SmGui::FillWidth();
        if (SmGui::Combo(("##network_source_proto_" + _this->name).c_str(), &_this->protoId, _this->protocols.txt)) {
            _this->proto = _this->protocols.value(_this->protoId);
            config.edit().section(_this->name).set("protocol", _this->protocols.key(_this->protoId));
        }

        // Sample type selector
        SmGui::LeftLabel("Sample type");
        SmGui::FillWidth();
        if (SmGui::Combo(("##network_source_samp_" + _this->name).c_str(), &_this->sampTypeId, _this->sampleTypes.txt)) {
            _this->sampType = _this->sampleTypes.value(_this->sampTypeId);
            config.edit().section(_this->name).set("sampleType", _this->sampleTypes.key(_this->sampTypeId));
        }

        // Samplerate selector
        SmGui::LeftLabel("Samplerate");
        SmGui::FillWidth();
        if (SmGui::InputInt(("##network_source_sr_" + _this->name).c_str(), &_this->tempSamplerate)) {
            // Prevent silly values from silly users
            _this->tempSamplerate = std::max<int>(_this->tempSamplerate, 1000);
        }
        bool applyEn = (!running && _this->tempSamplerate != _this->samplerate);
        if (!applyEn) { SmGui::BeginDisabled(); }
        SmGui::FillWidth();
        if (SmGui::Button(("Apply##network_source_apply_" + _this->name).c_str())) {
            _this->samplerate = _this->tempSamplerate;
            core::setInputSampleRate(_this->samplerate);
            config.edit().section(_this->name).set("samplerate", _this->samplerate);
        }
        if (!applyEn) { SmGui::EndDisabled(); }

        if (_this->tempSamplerate != _this->samplerate) {
            SmGui::TextColored(ImVec4(1.0f, 1.0f, 0.0f, 1.0f), "Warning: Samplerate not applied yet");
        }

        if (running) { SmGui::EndDisabled(); }

        if (const char* status = _this->status()) { SmGui::Text(status); }
        else if (!_this->playbackError.empty()) {
            SmGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), _this->playbackError.c_str());
        }
    }

    std::string name;
    bool enabled = true;
    std::shared_ptr<network_source::Client::Stream> stream = std::make_shared<network_source::Client::Stream>();
    SourceManager::SourceHandler handler;
    sources::PlaybackRequest playback;
    std::string playbackError;
    std::unique_ptr<network_source::Session> session;
    network_source::Client* client = nullptr;
    const char* shownStatus = nullptr;
    double freq = 0.0;

    int samplerate = 1000000;
    int tempSamplerate = 1000000;
    Protocol proto = PROTOCOL_UDP;
    int protoId;
    SampleType sampType = SampleType::Int16;
    int sampTypeId;
    char hostname[1024] = "localhost";
    int port = 1234;

    OptionList<std::string, Protocol> protocols;
    OptionList<std::string, SampleType> sampleTypes;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    config.setPath(core::args["root"].s() + "/network_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new NetworkSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (NetworkSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
