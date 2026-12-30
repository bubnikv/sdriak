#include "qmxserver_playback.h"

#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <imgui.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>

#include <cmath>
#include <cstdio>
#include <limits>

SDRPP_MOD_INFO{
    /* Name:            */ "qmxserver_source",
    /* Description:     */ "QMX Server source module for SDRIAK",
    /* Author:          */ "OK1IAK",
    /* Version:         */ 0, 0, 1,
    /* Max instances    */ 1
};

ConfigManager config;

class QmxServerSourceModule : public ModuleManager::Instance {
public:
    explicit QmxServerSourceModule(const std::string& name)
        : hostLabel("##_qmxserver_srv_host_" + name), portLabel("##_qmxserver_srv_port_" + name) {
        // A downstream SDRIAK client connects directly to a QMX server.
        if (core::args["server"].b()) { return; }

        {
            auto saved = config.read();
            std::string host;
            if (saved.tryGet("hostname", host)) { std::snprintf(hostname, sizeof hostname, "%s", host.c_str()); }
            saved.tryGet("port", port);
        }

        stream = std::make_shared<qmxserver::Client::Stream>();
        handler.ctx = this;
        handler.selectHandler = selected;
        handler.deselectHandler = deselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = stream.get();
        handler.info.sourceInterface = SourceManager::SourceInterface::NetworkClient;
        sigpath::sourceManager.registerSource("QMX Server", &handler);
    }

    ~QmxServerSourceModule() {
        if (core::args["server"].b()) { return; }
        playback.stop();
        sigpath::sourceManager.unregisterSource("QMX Server");
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { enabled = false; }
    bool isEnabled() { return enabled; }

private:
    using State = qmxserver::Playback::State;

    static void selected(void*) {
        core::setInputSampleRate(qmxserver::kSampleRate);
        sources::playbackSession().playLocked = false;
        sigpath::sourceManager.setTuningLimits(100000.0, 60000000.0);
    }

    static void deselected(void* ctx) {
        stop(ctx);
        sigpath::sourceManager.clearTuningLimits();
    }

    static void start(void* ctx) {
        auto& source = *static_cast<QmxServerSourceModule*>(ctx);
        if (source.playback.state() != State::Idle) { return; }
        sources::playbackSession().defer();
        source.playback.start(source.hostname, source.port, source.stream);
    }

    static void stop(void* ctx) { static_cast<QmxServerSourceModule*>(ctx)->playback.stop(); }
    static void uiTick(void* ctx) { static_cast<QmxServerSourceModule*>(ctx)->serviceSession(); }
    static void menuHandler(void* ctx) { static_cast<QmxServerSourceModule*>(ctx)->drawMenu(); }

    static void tune(double hz, void* ctx) {
        if (!std::isfinite(hz) || hz < 0.0 || hz >= double(std::numeric_limits<int64_t>::max())) { return; }
        auto& source = *static_cast<QmxServerSourceModule*>(ctx);
        source.playback.setFrequency(int64_t(std::round(hz)));
    }

    void serviceSession() {
        const auto previous = playback.state();
        playback.tick(qmxserver::Playback::Clock::now());
        if (playback.state() == previous) { return; }
        if (playback.state() == State::Streaming) { sources::playbackSession().confirm(); }
        else if (playback.state() == State::Idle) {
            flog::warn("QMX Server: {}", playback.error());
            sources::playbackSession().fail(playback.error());
        }
    }

    void drawMenu() {
        const auto state = playback.state();
        const bool active = state != State::Idle;
        if (active) { SmGui::BeginDisabled(); }
        if (SmGui::InputText(hostLabel.c_str(), hostname, sizeof hostname)) {
            config.edit().set("hostname", std::string(hostname));
        }
        SmGui::SameLine();
        SmGui::FillWidth();
        if (SmGui::InputInt(portLabel.c_str(), &port, 0, 0)) { config.edit().set("port", port); }
        if (active) { SmGui::EndDisabled(); }

        if (state == State::Connecting) { SmGui::Text("Connecting..."); }
        else if (state == State::WaitingForIq) { SmGui::Text("Waiting for IQ..."); }
        else if (state == State::Streaming) { SmGui::Text("Streaming"); }
        else if (state == State::Reconnecting) {
            SmGui::TextF("Reconnecting (attempt %zu)...", playback.reconnectAttempt());
        }
        else if (playback.error().empty()) { SmGui::Text("Not connected"); }
        else { SmGui::TextColoredF(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s", playback.error().c_str()); }
        if (!playback.serverResponding()) {
            SmGui::TextColoredF(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "%s", "Server not responding to tuning");
        }
        const auto dropped = playback.droppedIqBlocks();
        if (dropped != 0) { ImGui::Text("Dropped IQ blocks: %llu", static_cast<unsigned long long>(dropped)); }
    }

    bool enabled = true;
    const std::string hostLabel;
    const std::string portLabel;
    char hostname[1024] = "localhost";
    int port = 5555;

    SourceManager::SourceHandler handler;
    std::shared_ptr<qmxserver::Client::Stream> stream;
    qmxserver::Playback playback;
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/qmxserver_config.json");
    config.load(json({{"hostname", "localhost"}, {"port", 5555}, {"devices", json::object()}}));
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new QmxServerSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete static_cast<QmxServerSourceModule*>(instance);
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
