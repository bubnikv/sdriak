#include "sdriak_server_session.h"
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/style.h>
#include <config.h>
#include <gui/widgets/stepped_slider.h>
#include <utils/optionlist.h>
#include <gui/dialogs/dialog_box.h>
#include <gui/remote/recent.h>
#include <gui/remote/tcp_probe.h>
#include <atomic>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cmath>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "sdriak_server_source",
    /* Description:     */ "SDRIAK Server source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 2, 0,
    /* Max instances    */ 1
};

ConfigManager config;

class SDRIAKServerSourceModule : public ModuleManager::Instance {
public:
    SDRIAKServerSourceModule(std::string name) {
        this->name = name;

        // Yeah no server-ception, sorry...
        if (core::args["server"].b()) { return; }

        // Initialize lists
        sampleTypeList.define("Int8", dsp::compression::PCM_TYPE_I8);
        sampleTypeList.define("Int16", dsp::compression::PCM_TYPE_I16);
        sampleTypeList.define("Float32", dsp::compression::PCM_TYPE_F32);
        sampleTypeId = sampleTypeList.valueId(dsp::compression::PCM_TYPE_I16);

        prebufferList.define("Disabled", 0);
        prebufferList.define("50 ms", 50);
        prebufferList.define("100 ms", 100);
        prebufferList.define("250 ms", 250);
        prebufferList.define("500 ms", 500);
        prebufferList.define("1000 ms", 1000);
        rxPrebufferId = prebufferList.valueId(100);

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = stream.get();

        // Load config
        {
            auto configAccess = config.read();
            std::string hostStr;
            if (configAccess.tryGet("hostname", hostStr)) { std::snprintf(hostname, sizeof hostname, "%s", hostStr.c_str()); }
            configAccess.tryGet("port", port);
            configAccess.tryGet("viaProxy", viaProxy);
        }
        loadPasswordForServer();

        handler.info.sourceInterface = SourceManager::SourceInterface::NetworkClient;
        sigpath::sourceManager.registerSource("SDRIAK Server", &handler);

        // The remote browser runs in the GUI only.
        if (!core::args["server"].b()) {
            remote::RemoteHandler remoteHandler;
            remoteHandler.kind = remote::RemoteKind::SDRIAKServer;
            remoteHandler.sourceName = "SDRIAK Server";
            remoteHandler.supportsTls = false;
            remoteHandler.probe = [this](const remote::RemoteEntry& entry, const std::atomic<bool>& cancel) {
                return remote::probeTcp(entry, cancel, 0, config.read().value("viaProxy", false));
            };
            remoteHandler.connect = [this](const remote::RemoteEntry& entry) { connectRemote(entry); };
            remoteHandler.connectBlockedReason = [this] {
                return connecting() ? "Wait for the current connection attempt" : "";
            };
            sigpath::remoteRegistry.registerHandler(remoteHandler);
        }
    }

    ~SDRIAKServerSourceModule() {
        // Server mode: the constructor returned before registering.
        if (core::args["server"].b()) { return; }
        if (running) { sources::playbackSession().stop(); }
        retireSession();
        sigpath::remoteRegistry.unregisterHandler(remote::RemoteKind::SDRIAKServer);
        sigpath::sourceManager.unregisterSource("SDRIAK Server");
    }

    void postInit() {}

    void enable() {
        enabled = true;
    }

    void disable() {
        if (running) { sources::playbackSession().stop(); }
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    static void menuSelected(void* ctx) {
        auto& source = *static_cast<SDRIAKServerSourceModule*>(ctx);
        if (source.connected()) {
            // The source manager attaches our stream after this callback.
            source.remoteStateNeedsApply = true;
        }
        sources::playbackSession().playLocked = !source.connected();
    }

    static void menuDeselected(void* ctx) {
        auto& source = *static_cast<SDRIAKServerSourceModule*>(ctx);
        if (source.connecting()) { source.retireSession(); }
        source.playbackFailure.reset();
        sources::playbackSession().playLocked = false;
        sigpath::sourceManager.clearTuningLimits();
    }

    static void uiTick(void* ctx) {
        static_cast<SDRIAKServerSourceModule*>(ctx)->serviceConnection();
    }

    void serviceConnection() {
        if (session) {
            if (const auto* error = session->error()) { connectionFailed(*error); return; }
            if (client && !client->isOpen()) {
                const auto* upstreamError = client->upstreamError();
                connectionFailed(upstreamError ? *upstreamError : "Disconnected from the SDRIAK server");
                return;
            }
            if (!client) {
                if (auto* connectedClient = session->client()) {
                    client = connectedClient;
                    deviceInit();
                    remoteStateNeedsApply = true;
                    remote::recordRecent(remote::manualEntry(remote::RemoteKind::SDRIAKServer, {"tcp", hostname, port, ""}));
                }
            }
        }
        sources::playbackSession().playLocked = !connected() || session->startupActionPending();
        if (!connected()) {
            if (running && !session) { connectionFailed(connectionError); }
            return;
        }
        server::Client::MenuAction rejected;
        if (session->takeRejectedStartupEdit(rejected)) { client->rejectStartupEdit(rejected); }
        session->takeStartupActionError(startupActionError);
        server::Session::PlaybackFailure failure;
        if (session->takePlaybackFailure(failure) && failure.playbackId == playRequest) {
            sources::playbackSession().fail(failure.reason);
            playbackFailure = std::move(failure);
        }
        if (playbackFailure && playbackFailure->sourceId != client->remoteSourceId()) {
            playbackFailure.reset();
            sources::playbackSession().clearFailure();
        }

        // A pending rate must reach the local graph before new playback.
        if (!applyRemoteState()) { return; }
        if (session->startupActionPending()) { return; }
        // A blur commit gets an authoritative menu reply. Use that reply as
        // the baseline for the next edit, including when Play is pressed.
        if (!playRequest && session->remoteMenuBusy()) { return; }
        if (!running) {
            std::vector<server::Client::MenuAction> edits;
            client->collectStartupEdits(edits, true);
            if (!edits.empty()) {
                const std::string id = edits.front().id;
                menuQueueFull = !session->queueMenuAction(std::move(edits.front()));
                if (!menuQueueFull) {
                    droppedMenuAction.clear();
                    client->markStartupEditSubmitted(id);
                }
            }
            return;
        }
        const double frequency = freq.load();
        if (!playRequest) {
            std::vector<server::Client::MenuAction> edits;
            if (auto error = client->collectStartupEdits(edits); !error.empty()) {
                sources::playbackSession().fail(std::move(error));
                return;
            }
            playRequest = session->play(frequency, std::move(edits));
            if (!playRequest) {
                sources::playbackSession().fail("The remote menu is busy. Press Play again after its settings have synced");
                return;
            }
            client->markStartupEditsSubmitted();
            droppedMenuAction.clear();
        }
        else { session->tune(frequency); }
        if (session->receivedFirstIq(playRequest)) {
            client->clearStartupEdits();
            playbackFailure.reset();
            sources::playbackSession().confirm();
        }
    }

    void submitStartupAction(server::Client::MenuAction action) {
        std::vector<server::Client::MenuAction> edits;
        startupActionError = client->collectStartupEdits(edits, false, &action);
        if (!startupActionError.empty()) { return; }
        std::vector<std::string> ids;
        for (const auto& edit : edits) { ids.push_back(edit.id); }
        if (!session->queueStartupAction(std::move(action), std::move(edits))) {
            startupActionError = "Remote menu busy. Try Connect again.";
            return;
        }
        for (const auto& id : ids) { client->markStartupEditSubmitted(id); }
    }

    static void start(void* ctx) {
        auto& source = *static_cast<SDRIAKServerSourceModule*>(ctx);
        if (source.running) { return; }
        source.running = true;
        sources::playbackSession().defer();
        if (!source.session) { source.tryConnect(); }
    }

    static void stop(void* ctx) {
        auto& source = *static_cast<SDRIAKServerSourceModule*>(ctx);
        if (!source.running) { return; }
        source.running = false;
        source.playRequest = 0;
        if (source.connecting()) { source.retireSession(); }
        else if (source.session) { source.session->stop(); }
    }

    static void tune(double freq, void* ctx) {
        if (std::isfinite(freq)) { static_cast<SDRIAKServerSourceModule*>(ctx)->freq = freq; }
    }

    static void menuHandler(void* ctx) {
        SDRIAKServerSourceModule* _this = (SDRIAKServerSourceModule*)ctx;

        float menuWidth = ImGui::GetContentRegionAvail().x;

        bool connected = _this->connected();
        const bool connecting = _this->connecting();

        ImGui::GenericDialog("##sdrpp_srv_src_err_dialog", _this->serverBusy, GENERIC_DIALOG_BUTTONS_OK, [=](){
            ImGui::TextUnformatted("This server is already in use.");
        });
        ImGui::GenericDialog("##sdrpp_srv_src_auth_dialog", _this->authFailed, GENERIC_DIALOG_BUTTONS_OK, [=](){
            ImGui::TextUnformatted("Authentication failed.");
        });

        if (connected || connecting) { style::beginDisabled(); }
        if (ImGui::InputText(CONCAT("##sdrpp_srv_srv_host_", _this->name), _this->hostname, 1023)) {
            config.edit().set("hostname", _this->hostname);
            _this->loadPasswordForServer();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt(CONCAT("##sdrpp_srv_srv_port_", _this->name), &_this->port, 0, 0)) {
            config.edit().set("port", _this->port);
            _this->loadPasswordForServer();
        }
        // CONNECT through the Network proxy; many proxies allow it only to 443.
        if (ImGui::Checkbox(CONCAT("Through the proxy##sdrpp_srv_srv_proxy_", _this->name), &_this->viaProxy)) {
            config.edit().set("viaProxy", _this->viaProxy);
        }
        ImGui::LeftLabel("Password");
        ImGui::FillWidth();
        if (ImGui::InputTextWithHint(CONCAT("##sdrpp_srv_srv_password_", _this->name), _this->savedAuthKeyValid ? "Saved" : "", _this->password, sizeof(_this->password), ImGuiInputTextFlags_Password)) {
            _this->savePasswordForServer();
        }
        if (_this->savedAuthKeyValid && _this->password[0] == 0) {
            if (ImGui::Button(CONCAT("Forget saved password##sdrpp_srv_srv_password_forget_", _this->name), ImVec2(menuWidth, 0))) {
                _this->clearPasswordForServer();
            }
        }
        if (connected || connecting) { style::endDisabled(); }

        if (_this->running) { style::beginDisabled(); }
        if (connecting) { style::beginDisabled(); }
        if (!connected && ImGui::Button("Connect##sdrpp_srv_source", ImVec2(menuWidth, 0))) {
            _this->tryConnect();
        }
        else if (connected && ImGui::Button("Disconnect##sdrpp_srv_source", ImVec2(menuWidth, 0))) {
            _this->retireSession();
        }
        if (connecting) { style::endDisabled(); }
        if (_this->running) { style::endDisabled(); }


        connected = _this->connected();
        if (connected) {
            ImGui::LeftLabel("Sample type");
            ImGui::FillWidth();
            if (ImGui::Combo("##sdrpp_srv_source_samp_type", &_this->sampleTypeId, _this->sampleTypeList.txt)) {
                _this->submitOptions();

                // Save config
                config.edit().section("servers", _this->devConfName).set("sampleType", _this->sampleTypeList.key(_this->sampleTypeId));
            }
            
            if (ImGui::Checkbox("Compression", &_this->compression)) {
                _this->submitOptions();

                // Save config
                config.edit().section("servers", _this->devConfName).set("compression", _this->compression);
            }

            ImGui::LeftLabel("RX prebuffer");
            ImGui::FillWidth();
            if (ImGui::Combo("##sdrpp_srv_source_rx_prebuf", &_this->rxPrebufferId, _this->prebufferList.txt)) {
                int prebufferMsec = _this->prebufferList[_this->rxPrebufferId];
                _this->submitOptions();
                config.edit().section("servers", _this->devConfName).set("rxPrebuffer", prebufferMsec);
            }

            bool dummy = true;
            style::beginDisabled();
            ImGui::Checkbox("Full IQ", &dummy);
            style::endDisabled();

            // Calculate datarate
            _this->frametimeCounter += ImGui::GetIO().DeltaTime;
            if (_this->frametimeCounter >= 0.2f) {
                _this->datarate = ((float)_this->client->bytes.exchange(0) / (_this->frametimeCounter * 1024.0f * 1024.0f)) * 8;
                _this->frametimeCounter = 0;
            }

            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            int bufferPercent = _this->session->bufferPercent();
            if (bufferPercent >= 0) {
                ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "Connected (%.3f Mbit/s, %d%% buffer)", _this->datarate, bufferPercent);
            }
            else {
                // Prebuffer disabled: the stream is a live bypass.
                ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "Connected (%.3f Mbit/s, live)", _this->datarate);
            }
            if (!_this->session->serverResponding()) {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "Server not responding, waiting for its reply");
            }

            ImGui::CollapsingHeader("Source [REMOTE]", ImGuiTreeNodeFlags_DefaultOpen);

            if (_this->playbackFailure) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
                ImGui::TextWrapped("%s", _this->playbackFailure->reason.c_str());
                ImGui::PopStyleColor();
            }
            const bool busy = _this->session->remoteMenuBusy();
            const bool applyingSettings = _this->session->startupActionPending();
            auto action = _this->client->drawMenu(busy, _this->running || applyingSettings, _this->playRequest != 0 || applyingSettings);
            if (action) {
                _this->droppedMenuAction.clear();
                if (action->startupAction) {
                    _this->menuQueueFull = false;
                    _this->submitStartupAction(std::move(*action));
                }
                else {
                    if (action->id == server::SERVER_SOURCE_SELECTOR_ID) { _this->startupActionError.clear(); }
                    _this->menuQueueFull = !_this->session->queueMenuAction(std::move(*action));
                }
            }
            if (applyingSettings) { ImGui::TextUnformatted("Applying connection settings..."); }
            if (!_this->startupActionError.empty()) { ImGui::TextWrapped("%s", _this->startupActionError.c_str()); }
            if (_this->menuQueueFull) { ImGui::TextUnformatted("Remote menu busy. Try the action again."); }
            std::string dropped;
            if (_this->session->takeDroppedMenuAction(dropped)) {
                // Show the visible part of the control's label.
                _this->droppedMenuAction = dropped.substr(0, dropped.find("##"));
                if (_this->droppedMenuAction.empty()) { _this->droppedMenuAction = "a control"; }
            }
            if (!_this->droppedMenuAction.empty()) {
                ImGui::TextWrapped("The server menu changed. Discarded the change to %s.", _this->droppedMenuAction.c_str());
            }
        }
        else {
            ImGui::TextUnformatted("Status:");
            ImGui::SameLine();
            ImGui::TextUnformatted(connecting ? "Connecting..." : "Not connected (--.--- Mbit/s)");
            if (!connecting && !_this->connectionError.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "Connection failed: %s", _this->connectionError.c_str());
            }
        }
    }

    bool connected() const { return client && client->isOpen(); }
    bool connecting() const { return session && !client; }

    bool applyRemoteState() {
        auto latest = remoteState;
        const auto read = client->pollRemoteState(latest);
        if (read == server::Client::StateRead::Busy) { return false; }
        if (read == server::Client::StateRead::Empty && !remoteStateNeedsApply) { return true; }

        const bool rateChanged = latest.rateRevision != remoteState.rateRevision;
        if (remoteStateNeedsApply || rateChanged) {
            core::setInputSampleRate(latest.sampleRate, rateChanged);
        }
        if (remoteStateNeedsApply || !(latest.limits == remoteState.limits)) {
            if (latest.limits) {
                // SourceManager converts the native span to the local tuning domain.
                sigpath::sourceManager.setTuningLimits(latest.limits->minimum, latest.limits->maximum);
            } else {
                sigpath::sourceManager.clearTuningLimits();
            }
        }
        remoteState = latest;
        remoteStateNeedsApply = false;
        client->acknowledgeSampleRate(latest.rateRevision);
        return true;
    }

    void retireSession() {
        client = nullptr;
        remoteState = {};
        remoteStateNeedsApply = false;
        if (session) { session->retire(); session.reset(); }
        playRequest = 0;
        playbackFailure.reset();
        menuQueueFull = false;
        droppedMenuAction.clear();
        startupActionError.clear();
    }

    void connectionFailed(std::string error) {
        if (error.empty()) { error = "Could not connect to the SDRIAK server"; }
        if (running) { sources::playbackSession().fail(error); }
        retireSession();
        connectionError = std::move(error);
        serverBusy = connectionError == "Server busy";
        authFailed = connectionError == "Authentication failed";
        sources::playbackSession().playLocked = true;
    }

    // The remote browser's Connect: the browser has selected this source.
    void connectRemote(const remote::RemoteEntry& entry) {
        if (running) { sources::playbackSession().stop(); }
        retireSession();
        std::snprintf(hostname, sizeof hostname, "%s", entry.target.host.c_str());
        port = entry.target.port;
        {
            auto configAccess = config.edit();
            configAccess.set("hostname", std::string(hostname));
            configAccess.set("port", port);
        }
        loadPasswordForServer();
        tryConnect();
    }

    void tryConnect() {
        if (connecting()) { return; }
        retireSession();
        connectionError.clear();
        if (port <= 0 || port > 65535) {
            connectionError = "Port must be between 1 and 65535";
            return;
        }
        serverBusy = false;
        authFailed = false;
        std::optional<server::AuthKey> auth;
        if (savedAuthKeyValid) { auth = savedAuthKey; }
        else if (password[0]) { server::deriveAuthKey(password, auth.emplace()); }
        try {
            session = server::Session::open(hostname, static_cast<uint16_t>(port), viaProxy, auth, stream);
        }
        catch (const std::exception& e) { connectionError = e.what(); }
        if (auth) { std::fill(auth->begin(), auth->end(), 0); }
    }

    void deviceInit() {
        // Generate the config name
        devConfName = serverConfigName();

        // Load settings. The read access unlocks on the way out of the scope,
        // including through an exception, so no hand-written unwind is needed.
        {
            auto configAccess = config.read();
            ConfigManager::ReadSection srv = configAccess.section("servers", devConfName);
            sampleTypeId = sampleTypeList.valueId(dsp::compression::PCM_TYPE_I16);
            std::string key;
            if (srv.tryGet("sampleType", key) && sampleTypeList.keyExists(key)) { sampleTypeId = sampleTypeList.keyId(key); }
            srv.tryGet("compression", compression);
            rxPrebufferId = prebufferList.valueId(100);
            int prebufferMsec = 0;
            if (srv.tryGet("rxPrebuffer", prebufferMsec) && prebufferList.valueExists(prebufferMsec)) { rxPrebufferId = prebufferList.valueId(prebufferMsec); }
        }

        submitOptions();
    }

    void submitOptions() {
        session->setOptions({sampleTypeList[sampleTypeId], compression, prebufferList[rxPrebufferId]});
    }

    static std::string makeServerConfigName(const char* host, int port) {
        char buf[4096];
        snprintf(buf, sizeof(buf), "%s:%05d", host, port);
        return std::string(buf);
    }

    std::string serverConfigName() const {
        return makeServerConfigName(hostname, port);
    }

    static std::string authRecordVersion() {
        return std::string(server::SERVER_AUTH_SALT);
    }

    static std::string authKeyToHex(const server::AuthKey& authKey) {
        static const char* hex = "0123456789abcdef";
        std::string out;
        out.resize(authKey.size() * 2);
        for (size_t i = 0; i < authKey.size(); i++) {
            out[i * 2] = hex[(authKey[i] >> 4) & 0x0f];
            out[i * 2 + 1] = hex[authKey[i] & 0x0f];
        }
        return out;
    }

    static int hexDigit(char c) {
        if (c >= '0' && c <= '9') { return c - '0'; }
        if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
        if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
        return -1;
    }

    static bool authKeyFromHex(const std::string& hex, server::AuthKey& authKey) {
        if (hex.size() != authKey.size() * 2) { return false; }
        for (size_t i = 0; i < authKey.size(); i++) {
            int hi = hexDigit(hex[i * 2]);
            int lo = hexDigit(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                std::fill(authKey.begin(), authKey.end(), 0);
                return false;
            }
            authKey[i] = (uint8_t)((hi << 4) | lo);
        }
        return true;
    }

    static json makePasswordRecord(const server::AuthKey& authKey) {
        json record = json::object();
        record["version"] = authRecordVersion();
        record["key"] = authKeyToHex(authKey);
        return record;
    }

    static bool loadPasswordRecord(const json& record, server::AuthKey& authKey) {
        if (!record.is_object() ||
            !record.contains("version") || !record["version"].is_string() ||
            !record.contains("key") || !record["key"].is_string()) {
            return false;
        }

        std::string version = record["version"];
        if (version != authRecordVersion()) { return false; }

        std::string key = record["key"];
        return authKeyFromHex(key, authKey);
    }

    void clearSavedAuthKey() {
        std::fill(savedAuthKey.begin(), savedAuthKey.end(), 0);
        savedAuthKeyValid = false;
    }

    void savePasswordForServer() {
        if (password[0] == 0) {
            clearSavedAuthKey();
            config.edit().section("servers", serverConfigName()).erase("password");
        }
        else {
            // PBKDF2 is deliberately expensive. Derive and serialize before
            // acquiring the config mutex; the edit itself is one JSON write.
            server::deriveAuthKey(std::string(password), savedAuthKey);
            savedAuthKeyValid = true;
            json record = makePasswordRecord(savedAuthKey);
            config.edit().section("servers", serverConfigName()).set("password", record);
        }
    }

    void clearPasswordForServer() {
        password[0] = 0;
        savePasswordForServer();
    }

    void loadPasswordForServer() {
        password[0] = 0;
        clearSavedAuthKey();

        const std::string configName = serverConfigName();
        json record = config.read().section("servers", configName).value("password", json());
        if (record.is_null()) { return; }

        server::AuthKey authKey{};
        if (record.is_object() && loadPasswordRecord(record, authKey)) {
            savedAuthKey = authKey;
            savedAuthKeyValid = true;
            std::fill(authKey.begin(), authKey.end(), 0);
            return;
        }

        // Unreadable record: drop it rather than keep prompting against it.
        auto configAccess = config.edit();
        ConfigManager::EditSection srv = configAccess.section("servers", configName);
        // Do not erase a value that another thread replaced after our snapshot.
        if (srv.value("password", json()) == record) {
            srv.erase("password");
        }
    }

    std::string name;
    bool enabled = true;
    bool running = false;

    std::atomic<double> freq{7100000.0};
    server::Client::RemoteState remoteState;
    bool remoteStateNeedsApply = false;
    uint64_t playRequest = 0;
    std::optional<server::Session::PlaybackFailure> playbackFailure;
    std::string connectionError;
    bool menuQueueFull = false;
    std::string droppedMenuAction;
    std::string startupActionError;
    bool serverBusy = false;
    bool authFailed = false;

    float datarate = 0;
    float frametimeCounter = 0;

    char hostname[1024] = "localhost";
    char password[256] = {};
    server::AuthKey savedAuthKey{};
    bool savedAuthKeyValid = false;
    int port = 50000;
    bool viaProxy = false;
    std::string devConfName = "";

    const std::shared_ptr<server::Session::Stream> stream = std::make_shared<server::Session::Stream>();
    SourceManager::SourceHandler handler{};

    OptionList<std::string, dsp::compression::PCMType> sampleTypeList;
    OptionList<std::string, int> prebufferList;
    int sampleTypeId;
    int rxPrebufferId;
    bool compression = false;

    std::shared_ptr<server::Session> session;
    server::Client* client = nullptr;

};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["hostname"] = "localhost";
    def["port"] = 5259;
    def["servers"] = json::object();
    config.setPath(core::args["root"].s() + "/sdriak_server_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SDRIAKServerSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (SDRIAKServerSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
