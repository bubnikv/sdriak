#include "rigctl_client.h"

#include <config.h>
#include <core.h>
#include <gui/app_suspension.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/ui_timer.h>
#include <imgui.h>
#include <module.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

SDRPP_MOD_INFO{
    /* Name:            */ "rigctl_client",
    /* Description:     */ "Client for the RigCTL protocol",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

class RigctlClientModule : public ModuleManager::Instance {
public:
    explicit RigctlClientModule(std::string name)
        : name(std::move(name)), hostLabel("##_rigctl_cli_host_" + this->name),
          portLabel("##_rigctl_cli_port_" + this->name), ifLabel("##_rigctl_if_freq_" + this->name),
          startLabel("Start##_rigctl_cli_stop_" + this->name), stopLabel("Stop##_rigctl_cli_stop_" + this->name) {
        {
            auto access = config.read();
            const auto saved = access.section(this->name);
            std::string savedHost;
            if (saved.tryGet("host", savedHost)) { std::snprintf(host, sizeof host, "%s", savedHost.c_str()); }
            if (saved.tryGet("port", port)) { port = std::clamp(port, 1, 65535); }
            double savedIf;
            if (saved.tryGet("ifFreq", savedIf) && std::isfinite(savedIf)) { ifFreq = savedIf; }
        }
        gui::menu.registerEntry(this->name, menuHandler, this, nullptr);
        gui::onAppSuspended().bindHandler(&suspendHandler);
    }

    ~RigctlClientModule() {
        gui::onAppSuspended().unbindHandler(&suspendHandler);
        stop();
        gui::menu.removeEntry(name);
    }

    void postInit() {}
    void enable() { enabled = true; }
    void disable() { stop(); enabled = false; }
    bool isEnabled() { return enabled; }

private:
    using Connection = rigctl_client::Connection;
    static constexpr auto kServiceInterval = std::chrono::milliseconds(50);

    void start() {
        if (!enabled) { return; }
        connection.start(host, port);
        serviceSession();
    }

    void stop() {
        serviceTimer.stop();
        connection.stop();
        if (panadapterActive) {
            panadapterActive = false;
            sigpath::sourceManager.setTuningMode(SourceManager::NORMAL);
        }
    }

    // From start() to stop(), also while the window draws no frame, but not
    // while the app is suspended.
    void serviceSession() {
        const auto now = Connection::Clock::now();
        serviceTimer.start(now + kServiceInterval);
        const auto update = connection.tick(now);
        if (update == Connection::Update::None) { return; }
        if (update == Connection::Update::Disconnected) {
            flog::warn("[Rigctl client] Disconnected: {}, reconnecting", connection.error());
            return;
        }

        auto tune = connection.tuneHandler();
        if (panadapterActive) { sigpath::sourceManager.setPanadapterTuneHandler(tune); }
        else {
            sigpath::sourceManager.setPanadapter(ifFreq, tune);
            panadapterActive = true;
        }
        if (const auto frequency = connection.initialFrequency()) {
            sigpath::sourceManager.reportPanadapterFrequency(*frequency);
        }
    }

    // Nothing plays while the app is suspended. The connection stays open; a
    // loss is noticed on resume.
    static void suspended(bool suspended, void* ctx) {
        auto& module = *static_cast<RigctlClientModule*>(ctx);
        if (suspended) { module.serviceTimer.stop(); }
        else if (module.connection.state() != Connection::State::Idle) { module.serviceSession(); }
    }

    static void menuHandler(void* ctx) {
        static_cast<RigctlClientModule*>(ctx)->drawMenu();
    }

    void drawMenu() {
        const float menuWidth = ImGui::GetContentRegionAvail().x;
        const bool active = connection.state() != Connection::State::Idle;
        if (!enabled || active) { style::beginDisabled(); }
        if (ImGui::InputText(hostLabel.c_str(), host, sizeof host)) {
            config.edit().section(name).set("host", std::string(host));
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt(portLabel.c_str(), &port, 0, 0)) {
            port = std::clamp(port, 1, 65535);
            config.edit().section(name).set("port", port);
        }
        if (!enabled || active) { style::endDisabled(); }

        if (!enabled) { style::beginDisabled(); }
        double editedIf = ifFreq;
        ImGui::LeftLabel("IF Frequency");
        ImGui::FillWidth();
        if (ImGui::InputDouble(ifLabel.c_str(), &editedIf, 100.0, 100000.0, "%.0f") && std::isfinite(editedIf)) {
            ifFreq = editedIf;
            if (panadapterActive) { sigpath::sourceManager.setPanadapterIF(ifFreq); }
            config.edit().section(name).set("ifFreq", ifFreq);
        }

        if (ImGui::ActionButton(active ? stopLabel.c_str() : startLabel.c_str())) {
            if (active) { stop(); }
            else { start(); }
        }
        if (!enabled) { style::endDisabled(); }

        const auto state = connection.state();
        if (state == Connection::State::Connected) {
            ImGui::TextColored(ImVec4(0.0, 1.0, 0.0, 1.0), "Connected");
            const int code = connection.tuneStatus();
            if (code != 0) { ImGui::TextWrapped("Tune rejected (RPRT %d)", code); }
            const int readCode = connection.frequencyReadStatus();
            if (readCode != 0) { ImGui::TextWrapped("Could not read the rig frequency (RPRT %d)", readCode); }
        }
        else if (state == Connection::State::Connecting) { ImGui::TextUnformatted("Connecting..."); }
        else if (state == Connection::State::Reconnecting) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.0f, 1.0f));
            ImGui::TextWrapped("Disconnected: %s, reconnecting", connection.error().c_str());
            ImGui::PopStyleColor();
        }
        else { ImGui::TextUnformatted("Idle"); }
    }

    const std::string name;
    const std::string hostLabel;
    const std::string portLabel;
    const std::string ifLabel;
    const std::string startLabel;
    const std::string stopLabel;
    bool enabled = true;
    bool panadapterActive = false;
    char host[1024] = "127.0.0.1";
    int port = 4532;
    double ifFreq = 8830000.0;

    Connection connection;
    gui::UiTimer serviceTimer{[this] { serviceSession(); }};
    EventHandler<bool> suspendHandler{suspended, this};
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/rigctl_client_config.json");
    config.load(json::object());
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new RigctlClientModule(std::move(name));
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete static_cast<RigctlClientModule*>(instance);
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
