#include <rtl_tcp_client.h>
#include <imgui.h>
#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/ui_dispatcher.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/smgui.h>
#include <gui/style.h>
#include <utils/optionlist.h>
#include <gui/remote/recent.h>
#include <gui/remote/tcp_probe.h>
#include <utils/first_iq_timeout.h>
#include <atomic>
#include <cstdio>
#include <cstring>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "rtl_tcp_source",
    /* Description:     */ "RTL-TCP source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 1, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;
using rtltcp::Setting;

class RTLTCPSourceModule : public ModuleManager::Instance {
public:
    RTLTCPSourceModule(std::string name) {
        this->name = name;

        // Define samplerates
        samplerates.define(250e3, "250KHz", 250e3);
        samplerates.define(1.024e6, "1.024MHz", 1.024e6);
        samplerates.define(1.536e6, "1.536MHz", 1.536e6);
        samplerates.define(1.792e6, "1.792MHz", 1.792e6);
        samplerates.define(1.92e6, "1.92MHz", 1.92e6);
        samplerates.define(2.048e6, "2.048MHz", 2.048e6);
        samplerates.define(2.16e6, "2.16MHz", 2.16e6);
        samplerates.define(2.4e6, "2.4MHz", 2.4e6);
        samplerates.define(2.56e6, "2.56MHz", 2.56e6);
        samplerates.define(2.88e6, "2.88MHz", 2.88e6);
        samplerates.define(3.2e6, "3.2MHz", 3.2e6);

        // Define direct sampling modes
        directSamplingModes.define(0, "Disabled", 0);
        directSamplingModes.define(1, "I branch", 1);
        directSamplingModes.define(2, "Q branch", 2);

        // Select the default samplerate instead of id 0
        srId = samplerates.valueId(2.4e6);

        // Load config
        {
            auto configAccess = config.read();
            std::string hostStr;
            if (configAccess.tryGet("host", hostStr)) { std::snprintf(ip, sizeof ip, "%s", hostStr.c_str()); }
            configAccess.tryGet("port", port);
            rawIq = configAccess.section("servers", serverConfigKey()).value("rawIq", false);
            double sr = 0.0;
            if (configAccess.tryGet("sampleRate", sr) && samplerates.keyExists(sr)) { srId = samplerates.keyId(sr); }
            int mode = 0;
            if (configAccess.tryGet("directSamplingMode", mode) && directSamplingModes.keyExists(mode)) { directSamplingId = directSamplingModes.keyId(mode); }
            configAccess.tryGet("ppm", ppm);
            configAccess.tryGet("gainIndex", gain);
            configAccess.tryGet("biasTee", biasTee);
            configAccess.tryGet("offsetTuning", offsetTuning);
            configAccess.tryGet("rtlAGC", rtlAGC);
            configAccess.tryGet("tunerAGC", tunerAGC);
        }

        // Update samplerate
        sampleRate = samplerates[srId];

        // Register source
        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = stream.get();
        sigpath::sourceManager.registerSource("RTL-TCP", &handler, serverTick);

        // The remote browser runs in the GUI only.
        if (!core::args["server"].b()) {
            remote::RemoteHandler remoteHandler;
            remoteHandler.kind = remote::RemoteKind::RtlTcp;
            remoteHandler.sourceName = "RTL-TCP";
            remoteHandler.supportsTls = false;
            remoteHandler.probe = [](const remote::RemoteEntry& entry, const std::atomic<bool>& cancel) {
                const bool rawIq = config.read().section("servers", entry.target.hostPort()).value("rawIq", false);
                return remote::probeTcp(entry, cancel, rawIq ? 0 : 12);
            };
            remoteHandler.connect = [this](const remote::RemoteEntry& entry) { connectRemote(entry); };
            sigpath::remoteRegistry.registerHandler(remoteHandler);
        }
    }

    ~RTLTCPSourceModule() {
        if (!core::args["server"].b()) { sigpath::remoteRegistry.unregisterHandler(remote::RemoteKind::RtlTcp); }
        stop(this);
        sigpath::sourceManager.unregisterSource("RTL-TCP");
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
    std::string serverConfigKey() const {
        return remote::RemoteTarget{"tcp", ip, port, ""}.hostPort();
    }

    void saveEndpoint() {
        clearPlaybackError();
        auto configAccess = config.edit();
        configAccess.set("host", std::string(ip));
        configAccess.set("port", port);
        rawIq = configAccess.section("servers", serverConfigKey()).value("rawIq", false);
    }

    void setRawIq(bool useRawIq) {
        clearPlaybackError();
        rawIq = useRawIq;
        config.edit().section("servers", serverConfigKey()).set("rawIq", rawIq);
    }

    void clearPlaybackError() {
        if (!playbackError.empty() && !core::args["server"].b()) { gui::mainWindow.clearPlaybackFailure(); }
        playbackError.clear();
        retryRawIq = false;
    }

    // The remote browser's Connect: the browser has selected this source.
    void connectRemote(const remote::RemoteEntry& entry) {
        std::snprintf(ip, sizeof ip, "%s", entry.target.host.c_str());
        port = entry.target.port;
        saveEndpoint();
        gui::mainWindow.setPlayState(true);
    }

    static void menuSelected(void* ctx) {
        RTLTCPSourceModule* _this = (RTLTCPSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate);
        if (!core::args["server"].b()) { gui::mainWindow.playButtonLocked = false; }
        flog::info("RTLTCPSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        RTLTCPSourceModule* _this = (RTLTCPSourceModule*)ctx;
        _this->retireSession();
        _this->clearPlaybackError();
        flog::info("RTLTCPSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        auto& source = *static_cast<RTLTCPSourceModule*>(ctx);
        if (source.playback != Playback::Idle) { return; }
        source.clearPlaybackError();
        source.playback = Playback::Connecting;
        const bool guiMode = !core::args["server"].b();
        if (guiMode) { gui::mainWindow.deferPlaybackStart(); }
        if (source.port <= 0 || source.port > 65535) {
            source.playbackError = "Port must be between 1 and 65535";
            return;
        }
        try {
            source.openSession(guiMode);
        }
        catch (const std::exception& e) {
            source.playbackError = e.what();
        }
    }

    static void stop(void* ctx) {
        static_cast<RTLTCPSourceModule*>(ctx)->retireSession();
    }

    static void tune(double freq, void* ctx) {
        RTLTCPSourceModule* _this = (RTLTCPSourceModule*)ctx;
        if (_this->client) {
            _this->client->setFrequency(freq);
        }
        _this->freq = freq;
        flog::info("RTLTCPSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    void openSession(bool guiMode) {
        std::function<void()> firstIq;
        if (guiMode) {
            request = std::make_shared<const int>(0);
            std::weak_ptr<const int> current = request;
            const auto uiGeneration = gui::uiDispatcher().generation();
            firstIq = [this, current, uiGeneration] {
                if (current.expired()) { return; }
                (void)gui::uiDispatcher().post([this, current] {
                    if (!current.expired()) { observeFirstIq(); }
                }, uiGeneration);
            };
        }
        greetingStatus = std::make_shared<rtltcp::GreetingStatus>();
        session = rtltcp::openSession(ip, static_cast<uint16_t>(port), stream, std::move(firstIq), rawIq, greetingStatus);
    }

    void retireSession() {
        request.reset();
        greetingStatus.reset();
        client = nullptr;
        playback = Playback::Idle;
        if (session) {
            session.reset(); // Cancels before waking a blocked IQ writer.
            stream->stopWriter();
        }
    }

    bool failPlayback(std::string reason, bool offerRawIq = false) {
        retireSession();
        playbackError = std::move(reason);
        retryRawIq = offerRawIq;
        const bool headless = core::args["server"].b();
        if (headless && retryRawIq) {
            playbackError += ". For a headerless server, enable Raw IQ (no greeting) in the source settings.";
        }
        flog::warn("RTL-TCP: {}", playbackError);
        if (!headless) {
            gui::mainWindow.reportPlaybackFailure(retryRawIq
                ? playbackError + "\nFor a headerless server, choose Retry as Raw IQ in the Source menu."
                : playbackError);
        }
        return false;
    }

    void observeFirstIq() {
        if (playback != Playback::WaitingForIq || !client || client->failureReason() || !client->receivedIq()) { return; }
        playback = Playback::Streaming;
        if (!core::args["server"].b()) { gui::mainWindow.confirmPlaybackStarted(); }
    }

    bool serviceSession() {
        if (playback == Playback::Idle) { return true; }
        if (!session) { return failPlayback(playbackError); }
        if (const auto* error = session->error()) { return failPlayback(*error, greetingStatus->retryRawIq); }
        if (!client) {
            client = session->client();
            if (!client) { return true; }
            client->start({freq, static_cast<uint32_t>(sampleRate), ppm, directSamplingId, gain,
                           rtlAGC, tunerAGC, biasTee, offsetTuning});
            firstIqDeadline = Clock::now() + sources::kFirstIqTimeout;
            playback = Playback::WaitingForIq;
            if (!core::args["server"].b()) {
                remote::recordRecent(remote::manualEntry(remote::RemoteKind::RtlTcp, {"tcp", ip, port, ""}));
            }
        }
        if (const auto* reason = client->failureReason()) { return failPlayback(reason); }
        observeFirstIq(); // Also consumes the outcome if the UI queue is full.
        if (playback == Playback::WaitingForIq && Clock::now() >= firstIqDeadline) {
            return failPlayback("RTL-TCP did not send IQ samples");
        }
        return true;
    }

    static void uiTick(void* ctx) {
        static_cast<RTLTCPSourceModule*>(ctx)->serviceSession();
    }

    static SourceManager::ServerUpdate serverTick(void* ctx) {
        auto& source = *static_cast<RTLTCPSourceModule*>(ctx);
        // The menu shows the playback stage, so each transition invalidates it.
        const auto stage = source.playback;
        if (!source.serviceSession()) { return {source.playbackError}; }
        return {{}, stage != source.playback};
    }

    static void menuHandler(void* ctx) {
        RTLTCPSourceModule* _this = (RTLTCPSourceModule*)ctx;

        const bool playRequested = _this->playback != Playback::Idle;
        if (playRequested) { SmGui::BeginDisabled(); }

        const bool headless = core::args["server"].b();
        const ImGuiInputTextFlags endpointFlags = headless ? ImGuiInputTextFlags_EnterReturnsTrue : 0;
        char host[sizeof _this->ip];
        std::memcpy(host, _this->ip, sizeof host);
        int port = _this->port;
        SmGui::ForceSync();
        const bool hostChanged = SmGui::InputText(CONCAT("##_ip_select_", _this->name), host, sizeof host, endpointFlags);
        SmGui::SameLine();
        SmGui::FillWidth();
        SmGui::ForceSync();
        const bool portChanged = SmGui::InputInt(CONCAT("##_port_select_", _this->name), &port, 0, 0, endpointFlags);
        if ((hostChanged || portChanged) && !playRequested && (std::strcmp(host, _this->ip) != 0 || port != _this->port)) {
            std::snprintf(_this->ip, sizeof _this->ip, "%s", host);
            _this->port = port;
            _this->saveEndpoint();
        }
        if (headless && !playRequested) { SmGui::Text("Press Enter to apply host or port."); }
        bool rawIq = _this->rawIq;
        if (SmGui::Checkbox(CONCAT("Raw IQ (no greeting)##_rtltcp_", _this->name), &rawIq)) {
            _this->setRawIq(rawIq);
        }

        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_rtltcp_sr_", _this->name), &_this->srId, _this->samplerates.txt)) {
            _this->sampleRate = _this->samplerates[_this->srId];
            core::setInputSampleRate(_this->sampleRate);
            config.edit().set("sampleRate", _this->sampleRate);
        }

        if (playRequested) { SmGui::EndDisabled(); }

        if (_this->playback == Playback::Connecting) { SmGui::Text("Connecting..."); }
        else if (_this->playback == Playback::WaitingForIq) { SmGui::Text("Waiting for IQ..."); }
        else if (_this->playback == Playback::Streaming) { SmGui::Text("Streaming"); }
        else if (!_this->playbackError.empty()) {
            const ImVec4 errorColor(1.0f, 0.35f, 0.35f, 1.0f);
            if (headless) {
                SmGui::TextColored(errorColor, _this->playbackError.c_str());
            }
            else {
                ImGui::PushStyleColor(ImGuiCol_Text, errorColor);
                ImGui::TextWrapped("%s", _this->playbackError.c_str());
                ImGui::PopStyleColor();
                if (_this->retryRawIq && ImGui::Button(CONCAT("Retry as Raw IQ##_rtltcp_", _this->name))) {
                    _this->setRawIq(true);
                    gui::mainWindow.setPlayState(true);
                }
            }
        }

        SmGui::LeftLabel("Direct Sampling");
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_rtltcp_ds_", _this->name), &_this->directSamplingId, "Disabled\0I branch\0Q branch\0")) {
            if (_this->client) {
                _this->client->set(Setting::DirectSampling, _this->directSamplingId);
                _this->client->set(Setting::GainIndex, _this->gain);
            }
            config.edit().set("directSamplingMode", _this->directSamplingId);
        }

        SmGui::LeftLabel("PPM Correction");
        SmGui::FillWidth();
        if (SmGui::InputInt(CONCAT("##_rtltcp_ppm_", _this->name), &_this->ppm, 1, 10)) {
            if (_this->client) {
                _this->client->set(Setting::Ppm, _this->ppm);
            }
            config.edit().set("ppm", _this->ppm);
        }

        if (_this->tunerAGC) { SmGui::BeginDisabled(); }
        SmGui::LeftLabel("Gain");
        SmGui::FillWidth();
        if (SmGui::SliderInt(CONCAT("##_gain_select_", _this->name), &_this->gain, 0, 28, SmGui::FMT_STR_NONE)) {
            if (_this->client) {
                _this->client->set(Setting::GainIndex, _this->gain);
            }
            config.edit().set("gainIndex", _this->gain);
        }
        if (_this->tunerAGC) { SmGui::EndDisabled(); }

        if (SmGui::Checkbox(CONCAT("Bias-T##_biast_select_", _this->name), &_this->biasTee)) {
            if (_this->client) {
                _this->client->set(Setting::BiasTee, _this->biasTee);
            }
            config.edit().set("biasTee", _this->biasTee);
        }

        if (SmGui::Checkbox(CONCAT("Offset Tuning##_biast_select_", _this->name), &_this->offsetTuning)) {
            if (_this->client) {
                _this->client->set(Setting::OffsetTuning, _this->offsetTuning);
            }
            config.edit().set("offsetTuning", _this->offsetTuning);
        }

        if (SmGui::Checkbox("RTL AGC", &_this->rtlAGC)) {
            if (_this->client) {
                _this->client->set(Setting::RtlAgc, _this->rtlAGC);
                if (!_this->rtlAGC) {
                    _this->client->set(Setting::GainIndex, _this->gain);
                }
            }
            config.edit().set("rtlAGC", _this->rtlAGC);
        }

        SmGui::ForceSync();
        if (SmGui::Checkbox("Tuner AGC", &_this->tunerAGC)) {
            if (_this->client) {
                _this->client->set(Setting::GainMode, !_this->tunerAGC);
                if (!_this->tunerAGC) {
                    _this->client->set(Setting::GainIndex, _this->gain);
                }
            }
            config.edit().set("tunerAGC", _this->tunerAGC);
        }
    }

    std::string name;
    bool enabled = true;
    std::shared_ptr<rtltcp::Client::Stream> stream = std::make_shared<rtltcp::Client::Stream>();
    double sampleRate;
    SourceManager::SourceHandler handler;
    using Clock = std::chrono::steady_clock;
    enum class Playback { Idle, Connecting, WaitingForIq, Streaming };
    Playback playback = Playback::Idle;
    Clock::time_point firstIqDeadline{};
    std::string playbackError;
    bool retryRawIq = false;
    std::unique_ptr<rtltcp::Session> session;
    std::shared_ptr<rtltcp::GreetingStatus> greetingStatus;
    std::shared_ptr<const int> request;
    rtltcp::Client* client = nullptr;
    double freq = 0;

    char ip[1024] = "localhost";
    int port = 1234;
    bool rawIq = false;
    int srId = 0;
    int directSamplingId = 0;
    int ppm = 0;
    int gain = 0;
    bool biasTee = false;
    bool offsetTuning = false;
    bool rtlAGC = false;
    bool tunerAGC = false;

    OptionList<double, double> samplerates;
    OptionList<int, int> directSamplingModes;
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/rtl_tcp_config.json");
    config.load(json({}));
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new RTLTCPSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (RTLTCPSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
