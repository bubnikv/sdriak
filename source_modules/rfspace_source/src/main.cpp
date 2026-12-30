#include <rfspace_client.h>
#include <imgui.h>
#include <utils/flog.h>
#include <signal_path/playback_request.h>
#include <module.h>
#include <gui/gui.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <config.h>
#include <utils/optionlist.h>
#include <gui/smgui.h>
#include <gui/remote/recent.h>
#include <gui/remote/tcp_probe.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "rfspace_source",
    /* Description:     */ "RFspace source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 1,
    /* Max instances    */ 1
};

ConfigManager config;

class RFSpaceSourceModule : public ModuleManager::Instance {
public:
    RFSpaceSourceModule(std::string name) {
        this->name = name;

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.applyStartupControl = applyRemoteEndpoint;
        handler.runStartupAction = runRemoteStartupAction;
        handler.stream = stream.get();

        // Load config
        {
            auto configAccess = config.read();
            std::string hostStr;
            if (configAccess.tryGet("hostname", hostStr)) { std::snprintf(hostname, sizeof hostname, "%s", hostStr.c_str()); }
            configAccess.tryGet("port", port);
        }

        handler.info.sourceInterface = SourceManager::SourceInterface::LocalNetworkDevice;
        sigpath::sourceManager.registerSource("RFspace", &handler, serverTick);

        // The remote browser runs in the GUI only.
        if (!core::args["server"].b()) {
            remote::RemoteHandler remoteHandler;
            remoteHandler.kind = remote::RemoteKind::NetSDR;
            remoteHandler.sourceName = "RFspace";
            remoteHandler.supportsTls = false;
            remoteHandler.probe = [](const remote::RemoteEntry& entry, const std::atomic<bool>& cancel) {
                return remote::probeTcp(entry, cancel);
            };
            remoteHandler.connect = [this](const remote::RemoteEntry& entry) { connectRemote(entry); };
            sigpath::remoteRegistry.registerHandler(remoteHandler);
        }
    }

    ~RFSpaceSourceModule() {
        retireSession();
        if (!core::args["server"].b()) { sigpath::remoteRegistry.unregisterHandler(remote::RemoteKind::NetSDR); }
        sigpath::sourceManager.unregisterSource("RFspace");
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
    // Play keeps its request while it connects. Connect starts over.
    void connectNow(bool playAfterConnect = false) {
        if (playAfterConnect) { retireConnection(); }
        else { retireSession(); }
        updatePlayButton();
        connectionError.clear();
        playback.clearFailure();
        try {
            if (!source_controls::validEndpointHost(hostname)) { throw std::runtime_error("Enter a host name or IP address"); }
            if (!source_controls::validEndpointPort(port)) { throw std::runtime_error("Port must be between 1 and 65535"); }
            session = rfspace::Client::openSession(hostname, static_cast<uint16_t>(port), stream);
        }
        catch (const std::exception& e) {
            connectionError = e.what();
        }
    }

    // The remote browser's Connect: the browser has selected this source.
    void connectRemote(const remote::RemoteEntry& entry) {
        std::snprintf(hostname, sizeof hostname, "%s", entry.target.host.c_str());
        port = entry.target.port;
        {
            auto configAccess = config.edit();
            configAccess.set("hostname", std::string(hostname));
            configAccess.set("port", port);
        }
        connectNow();
    }

    static std::string formatSampleRate(double bw) {
        char buf[48];
        if (bw >= 1000000.0) {
            std::snprintf(buf, sizeof buf, "%.1fMHz", bw / 1000000.0);
        }
        else if (bw >= 1000.0) {
            std::snprintf(buf, sizeof buf, "%.1fKHz", bw / 1000.0);
        }
        else {
            std::snprintf(buf, sizeof buf, "%.1fHz", bw);
        }
        return std::string(buf);
    }

    static float clampGain(float gain) {
        return std::isfinite(gain) ? std::clamp(gain, -30.0f, 0.0f) : 0.0f;
    }

    static void menuSelected(void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        core::setInputSampleRate(source.sampleRate);
        source.updatePlayButton();
    }

    static void menuDeselected(void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        source.stopPlayback();
        // Keep an established idle connection across source changes. An
        // in-flight admission belongs to the selection that requested it.
        if (!source.client) { source.retireSession(); }
        if (!core::args["server"].b()) { sources::playbackSession().playLocked = false; }
    }

    static void start(void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        if (!source.playback.request()) { return; }
        if (!source.session) { source.connectNow(true); }
    }

    static void stop(void* ctx) {
        static_cast<RFSpaceSourceModule*>(ctx)->stopPlayback();
    }

    static void tune(double freq, void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        source.freq = freq;
        if (source.client && source.run != 0) { source.client->setFrequency(freq); }
    }

    static void uiTick(void* ctx) {
        static_cast<RFSpaceSourceModule*>(ctx)->serviceSession();
    }

    static SourceManager::ServerUpdate serverTick(void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        const bool hadSession = bool(source.session);
        const bool wasConnected = source.client != nullptr;
        const auto stage = source.playback.stage();
        if (!source.serviceSession()) { return {source.connectionError}; }
        return {{}, hadSession != bool(source.session) || wasConnected != (source.client != nullptr) ||
                    stage != source.playback.stage()};
    }

    bool playbackRequested() const { return playback.requested(); }

    void updatePlayButton() {
        if (!core::args["server"].b()) { sources::playbackSession().playLocked = !client && !playbackRequested(); }
    }

    void retireConnection() {
        run = 0;
        client = nullptr;
        session.reset();
    }

    void retireSession() {
        playback.stop();
        retireConnection();
    }

    void stopPlayback() {
        if (!playbackRequested()) { return; }
        if (!client) {
            retireSession();
            updatePlayButton();
            return;
        }
        playback.stop();
        run = 0;
        client->stop();
    }

    bool failSession(std::string reason) {
        const bool wasPlaying = playback.stop();
        retireSession();
        updatePlayButton();
        connectionError = std::move(reason);
        flog::warn("RFSpace: {}", connectionError);
        if (wasPlaying) { playback.reportFailure(connectionError); }
        return !wasPlaying;
    }

    bool serviceSession() {
        // This mailbox is serviced by the selected-source tick, including
        // when the menu is hidden or the owner is the headless server.
        if (!session) {
            return playbackRequested() ? failSession(connectionError) : true;
        }
        if (const auto* error = session->error()) { return failSession(*error); }
        const bool connecting = client == nullptr;
        if (connecting) {
            client = session->client();
            if (!client) { return true; }
        }
        if (const auto* reason = client->failureReason()) { return failSession(reason); }
        if (connecting) {
            deviceInit();
            updatePlayButton();
            if (!core::args["server"].b()) {
                remote::recordRecent(remote::manualEntry(remote::RemoteKind::NetSDR, { "tcp", hostname, port, "" }));
            }
        }

        if (playback.starting()) {
            client->setFrequency(freq);
            run = client->start();
            playback.startedStreaming();
        }
        if (playback.waitingForIq() && client->receivedIq(run)) { playback.receivedIq(); }
        if (playback.overdue()) { return failSession("RFSpace did not send IQ samples"); }
        return true;
    }

    static constexpr char hostControl[] = "rfspace.host";
    static constexpr char portControl[] = "rfspace.port";
    static constexpr char connectAction[] = "rfspace.connect";

    static const char* applyRemoteEndpoint(const std::string& id, const source_controls::Value& value, void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        if (source.session || source.playbackRequested()) { return "Disconnect before changing the RFSpace endpoint"; }
        const char* error = source_controls::applyEndpointControl(id, value, hostControl, portControl, source.hostname, source.port);
        if (*error) { return error; }
        source.connectionError.clear();
        auto settings = config.edit();
        settings.set("hostname", std::string(source.hostname));
        settings.set("port", source.port);
        return "";
    }

    static std::string runRemoteStartupAction(const std::string& id, void* ctx) {
        auto& source = *static_cast<RFSpaceSourceModule*>(ctx);
        if (id != connectAction) { return "The selected source does not have this startup action"; }
        if (source.session) { return "An RFSpace connection is already active or pending"; }
        if (source.playbackRequested()) { return "Stop playback before connecting to RFSpace"; }
        source.connectNow();
        if (source.session) { return {}; }
        return source.connectionError.empty() ? "Could not start the RFSpace connection" : source.connectionError;
    }

    static void menuHandler(void* ctx) {
        RFSpaceSourceModule* _this = (RFSpaceSourceModule*)ctx;

        const bool connecting = _this->session && !_this->client;
        const bool connected = _this->client != nullptr;
        const bool playing = _this->playbackRequested();
        const bool headless = core::args["server"].b();
        const bool lockTarget = connected || connecting || playing;
        if (lockTarget) { SmGui::BeginDisabled(); }
        if (headless) {
            SmGui::RecordStartupControl({hostControl, "Host", std::string(_this->hostname), 0, sizeof _this->hostname - 1, {}});
            SmGui::RecordStartupControl({portControl, "Port", _this->port, 1, 65535, {}});
        }
        else {
            if (SmGui::InputText(CONCAT("##_rfspace_srv_host_", _this->name), _this->hostname, sizeof _this->hostname)) {
                config.edit().set("hostname", _this->hostname);
            }
            SmGui::SameLine();
            SmGui::FillWidth();
            if (SmGui::InputInt(CONCAT("##_rfspace_srv_port_", _this->name), &_this->port, 0, 0)) {
                config.edit().set("port", _this->port);
            }
        }
        if (lockTarget) { SmGui::EndDisabled(); }

        if (playing) { SmGui::BeginDisabled(); }
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (connected || connecting) {
            if (SmGui::Button(connected ? "Disconnect##rfspace_source" : "Cancel##rfspace_source") && !playing) {
                _this->retireSession();
                _this->updatePlayButton();
            }
        }
        else if (!playing) {
            if (headless) { SmGui::RecordStartupAction(connectAction, "Connect", {hostControl, portControl}); }
            else if (SmGui::Button("Connect##rfspace_source")) { _this->connectNow(); }
        }
        if (playing) { SmGui::EndDisabled(); }

        if (_this->client) {
            if (playing) { SmGui::BeginDisabled(); }

            int srId = _this->srId;
            SmGui::LeftLabel("Samplerate");
            SmGui::FillWidth();
            if (SmGui::Combo("##rfspace_source_samp_rate", &srId, _this->sampleRates.txt) && !playing
                && srId >= 0 && srId < _this->sampleRates.size()) {
                _this->srId = srId;
                _this->sampleRate = _this->sampleRates[_this->srId];
                _this->client->setSampleRate(_this->sampleRate);
                core::setInputSampleRate(_this->sampleRate);
                
                config.edit().section("devices", _this->devConfName).set("sampleRate", _this->sampleRates.key(_this->srId));
            }

            if (playing) { SmGui::EndDisabled(); }

            if (_this->client->deviceId() == rfspace::RFSPACE_DEV_ID_CLOUD_IQ) {
                int rfPortId = _this->rfPortId;
                SmGui::LeftLabel("Antenna Port");
                SmGui::FillWidth();
                if (SmGui::Combo("##rfspace_source_rf_port", &rfPortId, _this->rfPorts.txt)
                    && rfPortId >= 0 && rfPortId < _this->rfPorts.size()) {
                    _this->rfPortId = rfPortId;
                    _this->client->setPort(_this->rfPorts[_this->rfPortId]);

                    config.edit().section("devices", _this->devConfName).set("rfPort", _this->rfPorts.key(_this->rfPortId));
                }
            }

            SmGui::LeftLabel("Gain");
            SmGui::FillWidth();
            if (SmGui::SliderFloatWithSteps("##rfspace_source_gain", &_this->gain, -30, 0, 10, SmGui::FMT_STR_FLOAT_DB_NO_DECIMAL)) {
                _this->gain = clampGain(_this->gain);
                _this->client->setGain(_this->gain);

                config.edit().section("devices", _this->devConfName).set("gain", _this->gain);
            }

        }

        SmGui::Text("Status:");
        SmGui::SameLine();
        if (_this->playback.started()) { SmGui::Text(_this->playback.status()); }
        else if (_this->client) { SmGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), _this->connectedStr.c_str()); }
        else if (_this->session) { SmGui::Text("Connecting..."); }
        else if (!_this->connectionError.empty()) {
            SmGui::TextColoredF(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", _this->connectionError.c_str());
        }
        else { SmGui::Text("Not connected"); }
    }

    void deviceInit() {
        // Keep the saved host:port keys, including the port padding.
        char buf[sizeof hostname + 8];
        std::snprintf(buf, sizeof buf, "%s:%05d", hostname, port);
        devConfName = buf;
        connectedStr = "Connected (" + devConfName + ")";
        const bool hasMultiplePorts = client->deviceId() == rfspace::RFSPACE_DEV_ID_CLOUD_IQ;
        
        // Create samplerate list
        auto srs = client->getSamplerates();
        sampleRates.clear();
        for (auto& sr : srs) {
            sampleRates.define(sr, formatSampleRate(sr), sr);
        }
        
        // Create RF port list
        rfPorts.clear();
        rfPorts.define("Port 1", rfspace::RFSPACE_RF_PORT_1);
        if (hasMultiplePorts) {
            rfPorts.define("Port 2", rfspace::RFSPACE_RF_PORT_2);
        }

        // Load config
        srId = 0;
        rfPortId = 0;
        {
            auto configAccess = config.edit();
            ConfigManager::EditSection dev = configAccess.section("devices", devConfName);

            // Seed whatever this device is missing, which for a device never seen
            // before is the whole block.
            dev.ensure("sampleRate", sampleRates.key(0));
            dev.ensure("gain", 0);
            if (hasMultiplePorts) {
                dev.ensure("rfPort", rfPorts.key(0));
            }

            uint32_t sr = 0;
            if (dev.tryGet("sampleRate", sr) && sampleRates.keyExists(sr)) {
                srId = sampleRates.keyId(sr);
            }
            gain = 0;
            dev.tryGet("gain", gain);
            gain = clampGain(gain);
            std::string port;
            if (dev.tryGet("rfPort", port) && rfPorts.keyExists(port)) {
                rfPortId = rfPorts.keyId(port);
            }
        }

        // Set options
        sampleRate = sampleRates[srId];
        client->setSampleRate(sampleRate);
        core::setInputSampleRate(sampleRate);
        client->setFrequency(freq);
        client->setGain(gain);
        client->setPort(rfPorts[rfPortId]);
    }

    std::string name;
    bool enabled = true;
    sources::PlaybackRequest playback;
    uint64_t run = 0;
    double sampleRate = 1228800;
    double freq = 0;

    OptionList<uint32_t, uint32_t> sampleRates;
    int srId = 0;

    OptionList<std::string, rfspace::RFPort> rfPorts;
    int rfPortId = 0;

    float gain = 0;

    char hostname[1024] = "192.168.0.111";
    int port = 50000;
    std::string devConfName = "";
    std::string connectedStr = "";
    std::string connectionError;

    std::shared_ptr<rfspace::Client::Stream> stream = std::make_shared<rfspace::Client::Stream>();
    SourceManager::SourceHandler handler;

    std::unique_ptr<rfspace::Client::Session> session;
    rfspace::Client* client = nullptr;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["hostname"] = "192.168.0.111";
    def["port"] = 50000;
    def["devices"] = json::object();
    config.setPath(core::args["root"].s() + "/rfspace_source_config.json");
    config.load(def);
    config.enableAutoSave();

    // Check config in case a user has a very old version
    {
        auto configAccess = config.edit();
        if (!configAccess.contains("hostname") || !configAccess.contains("port") || !configAccess.contains("devices")) {
            configAccess.reset(def);
        }
    }
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new RFSpaceSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (RFSpaceSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
