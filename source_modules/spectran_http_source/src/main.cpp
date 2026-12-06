#include "spectran_http_client.h"

#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <module.h>
#include <signal_path/signal_path.h>
#include <utils/first_iq_timeout.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

SDRPP_MOD_INFO{
    /* Name:            */ "spectran_http_source",
    /* Description:     */ "Spectran V6 HTTP source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

class SpectranHTTPSourceModule : public ModuleManager::Instance {
public:
    explicit SpectranHTTPSourceModule(const std::string& name)
        : hostLabel("##spectran_http_host_" + name), portLabel("##spectran_http_port_" + name) {
        {
            auto saved = config.read();
            std::string host;
            if (saved.tryGet("hostname", host)) { std::snprintf(hostname, sizeof hostname, "%s", host.c_str()); }
            saved.tryGet("port", port);
        }
        handler.ctx = this;
        handler.selectHandler = selected;
        handler.deselectHandler = deselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = stream.get();

        sigpath::sourceManager.registerSource("Spectran HTTP", &handler, serverTick);
    }

    ~SpectranHTTPSourceModule() {
        retireSession();
        sigpath::sourceManager.unregisterSource("Spectran HTTP");
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    enum class Playback { Idle, Starting, WaitingForIq, Streaming };
    using Clock = std::chrono::steady_clock;

    static bool headless() { return core::args["server"].b(); }

    static void selected(void* ctx) {
        auto& source = *static_cast<SpectranHTTPSourceModule*>(ctx);
        core::setInputSampleRate(source.appliedSampleRate);
        source.updatePlayButton();
    }

    static void deselected(void* ctx) {
        auto& source = *static_cast<SpectranHTTPSourceModule*>(ctx);
        source.retireSession();
        source.headlessTuneBeforeConnect.reset();
        if (!headless()) { gui::mainWindow.playButtonLocked = false; }
    }

    static void start(void* ctx) {
        auto& source = *static_cast<SpectranHTTPSourceModule*>(ctx);
        if (source.playback != Playback::Idle) { return; }
        if (!headless()) { gui::mainWindow.deferPlaybackStart(); }
        if (!source.session) { source.connect(true); }
        else { source.playback = Playback::Starting; }
    }

    static void stop(void* ctx) {
        auto& source = *static_cast<SpectranHTTPSourceModule*>(ctx);
        if (source.playback == Playback::Idle) { return; }
        if (!source.client) {
            source.retireSession();
            source.updatePlayButton();
            return;
        }
        source.client->stop();
        source.playback = Playback::Idle;
        source.run = 0;
    }

    static void tune(double frequency, void* ctx) {
        auto& source = *static_cast<SpectranHTTPSourceModule*>(ctx);
        if (!std::isfinite(frequency) || frequency < 0 || frequency > 1'000'000'000'000) { return; }
        const auto center = uint64_t(std::round(frequency));
        if (!headless() && !source.report) { return; }
        source.tuneError.clear();
        if (source.client) { source.client->setCenterFrequency(center); }
        else if (headless()) { source.headlessTuneBeforeConnect = center; }
    }

    static void uiTick(void* ctx) {
        static_cast<SpectranHTTPSourceModule*>(ctx)->serviceSession();
    }

    static SourceManager::ServerUpdate serverTick(void* ctx) {
        auto& source = *static_cast<SpectranHTTPSourceModule*>(ctx);
        const bool hadSession = bool(source.session);
        const bool wasConnected = source.client != nullptr;
        const auto stage = source.playback;
        if (!source.serviceSession()) { return {source.connectionError}; }
        return {{}, hadSession != bool(source.session) || wasConnected != (source.client != nullptr) ||
                    stage != source.playback};
    }

    void updatePlayButton() {
        if (!headless()) { gui::mainWindow.playButtonLocked = client == nullptr; }
    }

    void connect(bool playAfterConnect = false) {
        retireSession();
        playback = playAfterConnect ? Playback::Starting : Playback::Idle;
        updatePlayButton();
        connectionError.clear();
        if (!headless()) { gui::mainWindow.clearPlaybackFailure(); }
        try {
            if (port <= 0 || port > 65535) { throw std::runtime_error("Port must be between 1 and 65535"); }
            session = SpectranHTTPClient::openSession(hostname, static_cast<uint16_t>(port), stream);
        }
        catch (const std::exception& e) {
            connectionError = e.what();
        }
    }

    void retireSession() {
        playback = Playback::Idle;
        run = 0;
        report.reset();
        tuneError.clear();
        client = nullptr;
        session.reset();
    }

    bool failSession(std::string reason) {
        const bool active = playback != Playback::Idle;
        retireSession();
        updatePlayButton();
        connectionError = std::move(reason);
        flog::warn("Spectran HTTP: {}", connectionError);
        if (active && !headless()) { gui::mainWindow.reportPlaybackFailure(connectionError); }
        return !active;
    }

    bool serviceSession() {
        if (!session) {
            return playback == Playback::Idle ? true : failSession(connectionError);
        }
        if (const auto* error = session->error()) { return failSession(*error); }
        if (!client) {
            client = session->client();
            if (!client) { return true; }
            updatePlayButton();
            if (headlessTuneBeforeConnect) {
                client->setCenterFrequency(*headlessTuneBeforeConnect);
                headlessTuneBeforeConnect.reset();
            }
        }
        if (auto error = client->streamError()) { return failSession(std::move(*error)); }

        // Apply at most one complete receiver report per owner tick. The
        // receive worker waits before publishing IQ that uses the new report.
        if (const auto next = client->metadataAfter(report ? report->revision : 0)) {
            const bool changedCenter = !report || report->centerFrequency != next->centerFrequency;
            if (!changedCenter || sigpath::sourceManager.reportCenterFrequency(double(next->centerFrequency))) {
                if (double(next->sampleRate) != appliedSampleRate) {
                    appliedSampleRate = double(next->sampleRate);
                    core::setInputSampleRate(appliedSampleRate);
                }
                report = next;
                client->acknowledgeMetadata(next->revision);
            }
        }

        if (auto error = client->takeTuneError()) {
            tuneError = std::move(*error);
            flog::warn("Spectran HTTP: {}", tuneError);
            if (!headless() && report) {
                sigpath::sourceManager.reportCenterFrequency(double(report->centerFrequency));
            }
        }

        if (playback == Playback::Starting) {
            run = client->start();
            firstIqDeadline = Clock::now() + sources::kFirstIqTimeout;
            playback = Playback::WaitingForIq;
        }
        if (playback == Playback::WaitingForIq) {
            if (client->receivedIq(run)) {
                playback = Playback::Streaming;
                if (!headless()) { gui::mainWindow.confirmPlaybackStarted(); }
            }
            else if (Clock::now() >= firstIqDeadline) { return failSession("Spectran HTTP did not send IQ samples"); }
        }
        return true;
    }

    static void menuHandler(void* ctx) {
        static_cast<SpectranHTTPSourceModule*>(ctx)->drawMenu();
    }

    void drawMenu() {
        const bool active = playback != Playback::Idle;
        const bool targetLocked = session || active;
        // SmGui still delivers headless actions for items drawn disabled.
        char hostDraft[sizeof hostname];
        std::memcpy(hostDraft, hostname, sizeof hostname);
        int portDraft = port;
        if (targetLocked) { SmGui::BeginDisabled(); }
        if (SmGui::InputText(hostLabel.c_str(), hostDraft, sizeof hostDraft) && !targetLocked) {
            std::memcpy(hostname, hostDraft, sizeof hostname);
            config.edit().set("hostname", std::string(hostname));
        }
        SmGui::SameLine();
        SmGui::FillWidth();
        if (SmGui::InputInt(portLabel.c_str(), &portDraft, 0, 0) && !targetLocked) {
            port = portDraft;
            config.edit().set("port", port);
        }
        if (targetLocked) { SmGui::EndDisabled(); }

        if (active) { SmGui::BeginDisabled(); }
        SmGui::FillWidth();
        SmGui::ForceSync();
        const char* action = client ? "Disconnect##spectran_http_source"
            : (session ? "Cancel##spectran_http_source" : "Connect##spectran_http_source");
        if (SmGui::Button(action) && !active) {
            if (session) {
                retireSession();
                updatePlayButton();
            }
            else { connect(); }
        }
        if (active) { SmGui::EndDisabled(); }

        if (playback == Playback::Streaming) { SmGui::Text("Streaming"); }
        else if (playback == Playback::WaitingForIq) { SmGui::Text("Waiting for IQ..."); }
        else if (client) { SmGui::Text("Connected"); }
        else if (session) { SmGui::Text("Connecting..."); }
        else if (connectionError.empty()) { SmGui::Text("Not connected"); }
        else { SmGui::TextColoredF(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", connectionError.c_str()); }
        if (!tuneError.empty()) { SmGui::TextColoredF(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", tuneError.c_str()); }
    }

    bool enabled = true;
    const std::string hostLabel;
    const std::string portLabel;
    char hostname[1024] = "localhost";
    int port = 54664;
    double appliedSampleRate = 5750000.0;
    std::shared_ptr<SpectranHTTPClient::Stream> stream = std::make_shared<SpectranHTTPClient::Stream>();
    SourceManager::SourceHandler handler;
    std::unique_ptr<SpectranHTTPClient::Session> session;
    SpectranHTTPClient* client = nullptr;
    Playback playback = Playback::Idle;
    uint64_t run = 0;
    Clock::time_point firstIqDeadline{};
    std::optional<SpectranHTTPClient::Metadata> report;
    std::optional<uint64_t> headlessTuneBeforeConnect;
    std::string connectionError;
    std::string tuneError;
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/spectran_http_config.json");
    config.load(json({{"hostname", "localhost"}, {"port", 54664}}));
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SpectranHTTPSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
