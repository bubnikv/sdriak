#include "export_session.h"

#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <utils/optionlist.h>
#include <utils/session_worker.h>
#include <algorithm>
#include <dsp/sink/handler_sink.h>
#include <signal_path/signal_path.h>
#include <gui/dialogs/dialog_box.h>
#include <core.h>
#include <cstdio>
#include <memory>
#include <gui/widgets/narrow_iq_notice.h>

SDRPP_MOD_INFO{
    /* Name:            */ "iq_exporter",
    /* Description:     */ "Export raw IQ through TCP or UDP",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ -1
};

ConfigManager config;

enum Mode {
    MODE_NONE = -1,
    MODE_BASEBAND,
    MODE_VFO
};

using iq_exporter::ExportSession;

class IQExporterModule : public ModuleManager::Instance {
public:
    IQExporterModule(std::string name) {
        this->name = name;

        // Define operating modes
        modes.define("Baseband", MODE_BASEBAND);
        modes.define("VFO", MODE_VFO);

        // Define VFO samplerates
        for (int i = 3000; i <= 192000; i <<= 1) {
            samplerates.define(i, getSrScaled(i), i);
        }
        for (int i = 250000; i < 1000000; i += 250000) {
            samplerates.define(i, getSrScaled(i), i);
        }
        for (int i = 1000000; i < 10000000; i += 500000) {
            samplerates.define(i, getSrScaled(i), i);
        }
        for (int i = 10000000; i <= 100000000; i += 5000000) {
            samplerates.define(i, getSrScaled(i), i);
        }

        // Define protocols
        protocols.define("TCP (Server)", PROTOCOL_TCP_SERVER);
        protocols.define("TCP (Client)", PROTOCOL_TCP_CLIENT);
        protocols.define("UDP", PROTOCOL_UDP);

        // Define sample types
        sampleTypes.define("Int8", SAMPLE_TYPE_INT8);
        sampleTypes.define("Int16", SAMPLE_TYPE_INT16);
        sampleTypes.define("Int32", SAMPLE_TYPE_INT32);
        sampleTypes.define("Float32", SAMPLE_TYPE_FLOAT32);

        // Define packet sizes
        // Powers of two from eight contain whole samples in all four formats.
        for (int i = 8; i <= ExportSession::kMaxPacketSize; i <<= 1) {
            char buf[16];
            sprintf(buf, "%d Bytes", i);
            packetSizes.define(i, buf, i);
        }

        // Load config
        bool autoStart = false;
        Mode nMode = MODE_BASEBAND;
        {
            auto configAccess = config.read();
            ConfigManager::ReadSection inst = configAccess.section(name);
            std::string modeStr;
            if (inst.tryGet("mode", modeStr) && modes.keyExists(modeStr)) { nMode = modes.value(modes.keyId(modeStr)); }
            int sr = 0;
            if (inst.tryGet("samplerate", sr) && samplerates.keyExists(sr)) { samplerate = samplerates.value(samplerates.keyId(sr)); }
            std::string protoStr;
            if (inst.tryGet("protocol", protoStr) && protocols.keyExists(protoStr)) { proto = protocols.value(protocols.keyId(protoStr)); }
            std::string sampTypeStr;
            if (inst.tryGet("sampleType", sampTypeStr) && sampleTypes.keyExists(sampTypeStr)) { sampType = sampleTypes.value(sampleTypes.keyId(sampTypeStr)); }
            int size = 0;
            if (inst.tryGet("packetSize", size) && packetSizes.keyExists(size)) { packetSize = packetSizes.value(packetSizes.keyId(size)); }
            std::string hostStr;
            if (inst.tryGet("host", hostStr)) { std::snprintf(hostname, sizeof hostname, "%s", hostStr.c_str()); }
            if (inst.tryGet("port", port)) { port = std::clamp<int>(port, 1, 65535); }
            inst.tryGet("running", autoStart);
        }

        // Set menu IDs
        modeId = modes.valueId(nMode);
        srId = samplerates.valueId(samplerate);
        protoId = protocols.valueId(proto);
        sampTypeId = sampleTypes.valueId(sampType);
        packetSizeId = packetSizes.valueId(packetSize);

        // The DSP callback transfers samples to the network worker.
        handler.init(&iqStream, dataHandler, this);

        // Set operating mode
        setMode(nMode);

        // Start if needed
        if (autoStart) { start(); }

        // Register menu entry
        gui::menu.registerEntry(name, menuHandler, this, this);
        if (!core::args["server"].b()) { gui::mainWindow.onFrameDraw.bindHandler(&frameHandler); }
    }

    ~IQExporterModule() {
        if (!core::args["server"].b()) { gui::mainWindow.onFrameDraw.unbindHandler(&frameHandler); }
        // Un-register menu entry
        gui::menu.removeEntry(name);

        // Stop networking
        stop();

        // Stop DSP
        setMode(MODE_NONE);

    }

    void postInit() {}

    void enable() {
        // Rebind streams and start DSP
        setMode(mode, true);

        // Restart networking if it was running
        if (wasRunning) { start(); }

        // Mark as running
        enabled = true;
    }

    void disable() {
        // Save running state
        wasRunning = bool(activeSession());

        // Stop networking
        stop();

        // Stop the DSP and unbind streams
        setMode(MODE_NONE);

        // Mark as disabled
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

    void start() {
        if (activeSession()) { return; }

        showError = false;
        errorStr.clear();
        try {
            auto next = std::make_shared<ExportSession>(
                ExportSession::Settings{hostname, port, proto, sampType, packetSize});
            if (!networkWorker) { networkWorker = std::make_unique<SessionWorker>(); }
            networkWorker->submit([next] { next->run(); });
            std::atomic_store(&session, std::move(next));
        }
        catch (const std::exception& e) {
            reportError(e.what());
        }
    }

    void stop() {
        if (auto previous = std::atomic_exchange(&session, std::shared_ptr<ExportSession>{})) {
            previous->cancel();
        }
    }

private:
    std::string getSrScaled(double sr) {
        char buf[1024];
        if (sr >= 1000000.0) {
            sprintf(buf, "%.1lf MS/s", sr / 1000000.0);
        }
        else if (sr >= 1000.0) {
            sprintf(buf, "%.1lf KS/s", sr / 1000.0);
        }
        else {
            sprintf(buf, "%.1lf S/s", sr);
        }
        return std::string(buf);
    }

    static void menuHandler(void* ctx) {
        IQExporterModule* _this = (IQExporterModule*)ctx;
        const auto session = _this->activeSession();
        const bool running = bool(session);
        float menuWidth = ImGui::GetContentRegionAvail().x;

        // Error message box
        ImGui::GenericDialog("##iq_exporter_err_", _this->showError, GENERIC_DIALOG_BUTTONS_OK, [=](){
            ImGui::Text("Error: %s", _this->errorStr.c_str());
        });
        
        if (!_this->enabled) { ImGui::BeginDisabled(); }
        
        if (running) { ImGui::BeginDisabled(); }

        // Mode selector
        ImGui::LeftLabel("Mode");
        ImGui::FillWidth();
        if (ImGui::Combo(("##iq_exporter_mode_" + _this->name).c_str(), &_this->modeId, _this->modes.txt)) {
            _this->setMode(_this->modes.value(_this->modeId));
            config.edit().section(_this->name).set("mode", _this->modes.key(_this->modeId));
        }
        if (_this->mode == MODE_BASEBAND) { ImGui::NarrowIQNotice(); }

        // In VFO mode, show samplerate selector
        if (_this->mode == MODE_VFO) {
            ImGui::LeftLabel("Samplerate");
            ImGui::FillWidth();
            if (ImGui::Combo(("##iq_exporter_sr_" + _this->name).c_str(), &_this->srId, _this->samplerates.txt)) {
                _this->samplerate = _this->samplerates.value(_this->srId);
                if (_this->vfo) {
                    _this->vfo->setBandwidthLimits(_this->samplerate, _this->samplerate, true);
                    _this->vfo->setSampleRate(_this->samplerate, _this->samplerate);
                }
                config.edit().section(_this->name).set("samplerate", _this->samplerates.key(_this->srId));
            }
        }

        // Mode protocol selector
        ImGui::LeftLabel("Protocol");
        ImGui::FillWidth();
        if (ImGui::Combo(("##iq_exporter_proto_" + _this->name).c_str(), &_this->protoId, _this->protocols.txt)) {
            _this->proto = _this->protocols.value(_this->protoId);
            config.edit().section(_this->name).set("protocol", _this->protocols.key(_this->protoId));
        }

        // Sample type selector
        ImGui::LeftLabel("Sample type");
        ImGui::FillWidth();
        if (ImGui::Combo(("##iq_exporter_samp_" + _this->name).c_str(), &_this->sampTypeId, _this->sampleTypes.txt)) {
            _this->sampType = _this->sampleTypes.value(_this->sampTypeId);
            config.edit().section(_this->name).set("sampleType", _this->sampleTypes.key(_this->sampTypeId));
        }

        // Packet size selector
        ImGui::LeftLabel("Packet size");
        ImGui::FillWidth();
        if (ImGui::Combo(("##iq_exporter_pkt_sz_" + _this->name).c_str(), &_this->packetSizeId, _this->packetSizes.txt)) {
            _this->packetSize = _this->packetSizes.value(_this->packetSizeId);
            config.edit().section(_this->name).set("packetSize", _this->packetSizes.key(_this->packetSizeId));
        }

        // Hostname and port field
        if (ImGui::InputText(("##iq_exporter_host_" + _this->name).c_str(), _this->hostname, sizeof(_this->hostname))) {
            config.edit().section(_this->name).set("host", _this->hostname);
        }
        ImGui::SameLine();
        ImGui::FillWidth();
        if (ImGui::InputInt(("##iq_exporter_port_" + _this->name).c_str(), &_this->port, 0, 0)) {
            _this->port = std::clamp<int>(_this->port, 1, 65535);
            config.edit().section(_this->name).set("port", _this->port);
        }

        if (running) { ImGui::EndDisabled(); }

        // Start/Stop buttons
        if (running || (!_this->enabled && _this->wasRunning)) {
            if (ImGui::Button(("Stop##iq_exporter_stop_" + _this->name).c_str(), ImVec2(menuWidth, 0))) {
                _this->stop();
                config.edit().section(_this->name).set("running", false);
            }
        }
        else {
            if (ImGui::Button(("Start##iq_exporter_start_" + _this->name).c_str(), ImVec2(menuWidth, 0))) {
                _this->start();
                config.edit().section(_this->name).set("running", true);
            }
        }

        // Status text
        using Status = ExportSession::Status;
        const auto current = _this->activeSession();
        const auto status = current ? current->status() : Status::Closed;
        ImGui::TextUnformatted("Status:");
        ImGui::SameLine();
        if (status == Status::Connected || status == Status::Sending) {
            ImGui::TextColored(ImVec4(0.0, 1.0, 0.0, 1.0), status == Status::Connected ? "Connected" : "Sending");
        }
        else if (status == Status::Listening) {
            ImGui::TextColored(ImVec4(1.0, 1.0, 0.0, 1.0), "Listening");
        }
        else if (status == Status::Opening) {
            ImGui::TextUnformatted(_this->proto == PROTOCOL_TCP_SERVER ? "Opening listener..." : "Opening connection...");
        }
        else if (!_this->enabled) {
            ImGui::TextUnformatted("Disabled");
        }
        else {
            ImGui::TextUnformatted("Idle");
        }

        if (!_this->enabled) { ImGui::EndDisabled(); }
    }

    void setMode(Mode newMode, bool forceSet = false) {
        // If there is no mode to change, do nothing
        if (!forceSet && mode == newMode) { return; }

        // Stop the DSP
        handler.stop();

        // Delete VFO or unbind IQ stream
        if (vfo) {
            sigpath::vfoManager.deleteVFO(vfo);
            vfo = NULL;
        }
        if (streamBound) {
            sigpath::iqFrontEnd.unbindIQStream(&iqStream);
            streamBound = false;
        }

        // If the mode was none, we're done
        if (newMode == MODE_NONE) { return; }

        // Create VFO or bind IQ stream
        if (newMode == MODE_VFO) {
            // Create VFO
            vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, 0, samplerate, samplerate, samplerate, samplerate, true);

            // Set its output as the input to the DSP
            handler.setInput(vfo->output);
        }
        else {
            // Bind IQ stream
            sigpath::iqFrontEnd.bindIQStream(&iqStream);
            streamBound = true;

            // Set its output as the input to the DSP
            handler.setInput(&iqStream);
        }

        // Start DSP
        handler.start();

        // Update mode
        mode = newMode;
        modeId = modes.valueId(newMode);
    }

    std::shared_ptr<ExportSession> activeSession() const {
        return std::atomic_load(&session);
    }

    void reportError(const std::string& reason) {
        errorStr = reason;
        showError = true;
        flog::error("[IQExporter] {}", reason);
    }

    static void serviceSession(MainWindow::FrameDrawArgs, void* ctx) {
        auto& module = *static_cast<IQExporterModule*>(ctx);
        if (const auto active = module.activeSession()) {
            const auto status = active->status();
            if (status == ExportSession::Status::Failed) { module.reportError(active->error()); }
            if (status == ExportSession::Status::Failed || status == ExportSession::Status::Closed) { module.stop(); }
        }
    }

    static void dataHandler(dsp::complex_t* data, int count, void* ctx) {
        const auto& module = *static_cast<IQExporterModule*>(ctx);
        if (const auto active = module.activeSession()) { active->consume(data, count); }
    }

    std::string name;
    bool enabled = true;

    Mode mode = MODE_NONE;
    int modeId;
    int samplerate = 1000000.0;
    int srId;
    Protocol proto = PROTOCOL_TCP_SERVER;
    int protoId;
    SampleType sampType = SAMPLE_TYPE_INT16;
    int sampTypeId;
    int packetSize = 1024;
    int packetSizeId;
    char hostname[1024] = "localhost";
    int port = 1234;
    bool wasRunning = false;

    bool showError = false;
    std::string errorStr = "";

    OptionList<std::string, Mode> modes;
    OptionList<int, int> samplerates;
    OptionList<std::string, Protocol> protocols;
    OptionList<std::string, SampleType> sampleTypes;
    OptionList<int, int> packetSizes;

    VFOManager::VFO* vfo = NULL;
    bool streamBound = false;
    dsp::stream<dsp::complex_t> iqStream;
    dsp::sink::Handler<dsp::complex_t> handler;

    EventHandler<MainWindow::FrameDrawArgs> frameHandler{serviceSession, this};
    std::unique_ptr<SessionWorker> networkWorker;
    std::shared_ptr<ExportSession> session;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    std::string root = (std::string)core::args["root"];
    config.setPath(root + "/iq_exporter_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new IQExporterModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (IQExporterModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
