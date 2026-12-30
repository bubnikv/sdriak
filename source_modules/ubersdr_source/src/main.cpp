// UberSDR source: wide IQ from an UberSDR receiver (madpsy/ka9q_ubersdr)
// over its native API. Protocol facts: doc/research/ubersdr.md. The core
// design it plugs into: doc/design/network-spectrum.md.
#include <imgui.h>
#include <module.h>
#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <gui/style.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <signal_path/spectrum_provider.h>
#include <signal_path/iq_window_policy.h>
#include <utils/flog.h>
#include <utils/session_worker.h>
#include <gui/remote/browser.h>
#include <gui/remote/recent.h>

#include "ubersdr_session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

SDRPP_MOD_INFO{
    /* Name:            */ "ubersdr_source",
    /* Description:     */ "UberSDR source module for SDRIAK",
    /* Author:          */ "SDRIAK",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

namespace {
    // The primary IQ modes, narrowest first, with their nominal rates.
    struct IqMode {
        const char* key;
        const char* label;
        int rate;
    };
    constexpr IqMode kIqModes[] = {
        { "iq48", "48 kHz", 48000 },
        { "iq96", "96 kHz", 96000 },
        { "iq192", "192 kHz", 192000 },
        { "iq384", "384 kHz", 384000 },
    };
    constexpr int kIqModeCount = (int)(sizeof(kIqModes) / sizeof(kIqModes[0]));

    // Near-lossless IQ: the rounding error stays about 20 dB below the band
    // noise, which raises it by 0.04 dB.
    constexpr int kNearLosslessMarginDb = 20;

    SessionWorker& primaryWorker() {
        static auto* const worker = new SessionWorker;
        return *worker;
    }

    int modeIndex(const std::string& key) {
        for (int i = 0; i < kIqModeCount; i++) {
            if (key == kIqModes[i].key) { return i; }
        }
        return 0;
    }

    // "host:port", "host" or a URL, to scheme://host[:port] with no path.
    // Without a scheme: https, which 74 of 77 instances use.
    std::string normaliseBaseUrl(std::string s) {
        while (!s.empty() && (s.back() == '/' || s.back() == ' ')) { s.pop_back(); }
        while (!s.empty() && s.front() == ' ') { s.erase(s.begin()); }
        if (s.find("://") == std::string::npos) { s = "https://" + s; }
        const auto scheme = s.find("://");
        const auto path = s.find('/', scheme + 3);
        if (path != std::string::npos) { s.erase(path); }
        return s;
    }
}

class UberSDRSourceModule : public ModuleManager::Instance {
public:
    static constexpr int BUFFER_MS_MIN = 0;
    static constexpr int BUFFER_MS_MAX = 1000;
    static constexpr size_t RECENT_MAX = 8;
    explicit UberSDRSourceModule(std::string name) {
        this->name = name;
        // Not served headless: a client should reach the receiver directly.
        if (core::args["server"].b()) { return; }

        {
            auto configAccess = config.read();
            std::string url, password, mode;
            if (configAccess.tryGet("url", url)) { std::snprintf(urlBuf, sizeof urlBuf, "%s", url.c_str()); }
            if (configAccess.tryGet("password", password)) { std::snprintf(passwordBuf, sizeof passwordBuf, "%s", password.c_str()); }
            if (configAccess.tryGet("iqMode", mode)) { iqModeId = modeIndex(mode); }
            int ms = bufferMs;
            configAccess.tryGet("bufferMs", ms);
            bufferMs = std::clamp(ms, BUFFER_MS_MIN, BUFFER_MS_MAX);
            configAccess.tryGet("serverWaterfall", serverWaterfall);
            configAccess.tryGet("nearLossless", nearLossless);
            json recentJson = configAccess.value("recent", json::array());
            if (recentJson.is_array()) {
                for (const auto& r : recentJson) {
                    if (r.is_string() && recent.size() < RECENT_MAX) { recent.push_back(r.get<std::string>()); }
                }
            }
        }

        provider.module = this;

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = output.get();
        handler.info.sourceInterface = SourceManager::SourceInterface::NetworkClient;
        sigpath::sourceManager.registerSource("UberSDR", &handler);

        remote::RemoteHandler remoteHandler;
        remoteHandler.kind = remote::RemoteKind::UberSDR;
        remoteHandler.sourceName = "UberSDR";
        remoteHandler.probe = probe;
        remoteHandler.connect = [this](const remote::RemoteEntry& entry) { connectRemote(entry); };
        sigpath::remoteRegistry.registerHandler(remoteHandler);

        vfoDeleteHandler.handler = onVfoDelete;
        vfoDeleteHandler.ctx = this;
        sigpath::vfoManager.onVfoDelete.bindHandler(&vfoDeleteHandler);
    }

    ~UberSDRSourceModule() {
        if (core::args["server"].b()) { return; }
        sigpath::remoteRegistry.unregisterHandler(remote::RemoteKind::UberSDR);
        if (session) { sources::playbackSession().stop(); }
        retireSession();
        sigpath::vfoManager.onVfoDelete.unbindHandler(&vfoDeleteHandler);
        sigpath::sourceManager.unregisterSource("UberSDR");
    }

    void postInit() {}
    void shutdownReceiver() { retireSession(); }
    static void waitForShutdown() {
        primaryWorker().waitIdle();
        for (const auto& entry : secondaryWorkers()) { entry.second->worker.waitIdle(); }
    }
    void enable() { enabled = true; }
    void disable() {
        if (session) { sources::playbackSession().stop(); }
        enabled = false;
    }
    bool isEnabled() { return enabled; }

private:
    // The remote browser's Test: POST /connection, then the first decoded IQ
    // packet on /ws, then close. Worker thread.
    static remote::ProbeResult probe(const remote::RemoteEntry& entry, const std::atomic<bool>& cancel) {
        using Clock = ubersdr::Clock;
        remote::ProbeResult result;
        const std::string base = normaliseBaseUrl(entry.target.url());
        ubersdr::UberSDRClient client(ubersdr::UberSDRClient::newSessionId());
        const auto t0 = Clock::now();
        const auto admission = client.admit(base, std::string(), [&cancel] { return cancel.load(); });
        if (cancel) {
            result.reason = "cancelled";
            return result;
        }
        if (!admission.allowed) {
            result.reason = admission.reason.empty() ? "not admitted (HTTP " + std::to_string(admission.httpStatus) + ")" : admission.reason;
            return result;
        }
        result.rttMs = (int)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
        std::string modes;
        for (const auto& m : admission.iqModes) { modes += (modes.empty() ? "" : ", ") + m; }
        result.negotiated.emplace_back("IQ modes", modes.empty() ? "none" : modes);
        if (admission.maxSessionS > 0) { result.negotiated.emplace_back("Session limit", std::to_string(admission.maxSessionS / 60) + " min"); }
        result.negotiated.emplace_back("VFOs", std::to_string(admission.vfos));

        std::string mode;
        for (const auto& candidate : kIqModes) {
            if (std::find(admission.iqModes.begin(), admission.iqModes.end(), candidate.key) != admission.iqModes.end()) {
                mode = candidate.key;
                break;
            }
        }
        if (mode.empty()) {
            result.reason = "no supported IQ mode advertised";
            return result;
        }
        std::atomic<int> rate{ 0 };
        std::atomic<bool> closed{ false };
        std::string error;
        client.onIQ = [&rate](const ubersdr::UberSDRClient::PacketInfo& info, const dsp::complex_t*, int count) {
            if (count > 0 && rate.load() == 0) { rate = info.sampleRate > 0 ? info.sampleRate : 1; }
        };
        client.onDisconnected = [&closed] { closed = true; };
        client.onError = [&](const std::string& reason) {
            error = reason;
            closed = true;
        };
        const double freq = entry.ranges.empty() ? 14074000.0 : (double)(entry.ranges.front().first + entry.ranges.front().second) / 2.0;
        client.start(base, mode, freq);
        const auto wsStart = Clock::now();
        while (!cancel && rate.load() == 0 && !closed && Clock::now() - wsStart < std::chrono::seconds(5)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        client.stop();
        if (cancel) { result.reason = "cancelled"; }
        else if (rate.load() > 0) {
            result.ok = true;
            result.negotiated.emplace_back("IQ rate", std::to_string(rate.load()) + " S/s");
        }
        else if (!error.empty()) { result.reason = error; }
        else { result.reason = closed ? "admitted, but the IQ stream closed" : "admitted, but no IQ within 5 s"; }
        return result;
    }

    // The remote browser's Connect: the browser has selected this source.
    void connectRemote(const remote::RemoteEntry& entry) {
        const std::string url = normaliseBaseUrl(entry.target.url());
        std::snprintf(urlBuf, sizeof urlBuf, "%s", url.c_str());
        config.edit().set("url", url);
        sources::playbackSession().play();
    }

    static void menuSelected(void* ctx) {
        UberSDRSourceModule* _this = (UberSDRSourceModule*)ctx;
        _this->appliedRate = kIqModes[_this->iqModeId].rate;
        core::setInputSampleRate(_this->appliedRate);
        flog::info("UberSDRSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        auto& source = *static_cast<UberSDRSourceModule*>(ctx);
        source.retireSession();
    }

    static void uiTick(void* ctx) {
        static_cast<UberSDRSourceModule*>(ctx)->serviceSession();
    }

    void serviceSession() {
        auto& workers = secondaryWorkers();
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->second->latest.expired()) { it = workers.erase(it); }
            else { ++it; }
        }
        if (!session) { return; }
        if (const auto* error = session->failure()) { failPlayback(*error); return; }
        if (!primary) {
            if (const auto* admission = session->admission()) { finishAdmission(*admission); }
            return;
        }
        if (const auto* error = primary->failure()) { failPlayback(*error); return; }

        const auto now = Clock::now();
        const int rate = primary->sampleRate();
        if (primary->firstIqTimedOut(now)) {
            failPlayback("No decoded IQ received (requires PCM v4)");
            return;
        }
        if (rate > 0 && rate != appliedRate) {
            appliedRate = rate;
            core::setInputSampleRate(rate);
            placedWidth = -1.0;
        }
        if (rate > 0 && !primaryReady) {
            primary->activate();
            primaryReady = true;
            status = "Connected";
            sources::playbackSession().confirm();
        }
        serverWaterfallTick();
        if (providerRegistered) {
            placeIQWindow();
            manageSecondaries(now);
        }
        sendPrimaryTune(now);
        primary->commitStaleTune(now);
    }

    // Server waterfall ------------------------------------------------------

    struct Provider : public SpectrumProvider {
        UberSDRSourceModule* module = nullptr;
        std::string name() const override { return "UberSDR"; }
        int binCount() const override { return 0; } // Use each presented row's actual count.
        std::vector<double> zoomSpans() const override { return module->zoomLadder; }
        void requestSpan(double spanHz) override { module->wantSpan = spanHz; }
        bool available() const override { return module->spectrumAlive(); }
        std::string unavailableReason() const override { return "no spectrum frames from the server"; }
        // Front-end dBFS.
        std::pair<float, float> defaultLevels() const override { return { -130.0f, -60.0f }; }
    };

    using Clock = ubersdr::Clock;
    static constexpr auto kFrameTimeout = std::chrono::seconds(3);
    static constexpr auto kViewInterval = std::chrono::milliseconds(200);  // at most 5 per second
    static constexpr auto kRateLimitBackoff = std::chrono::seconds(2);
    static constexpr double kMinBinBandwidth = 0.5;

    // The IQ the primary carries usefully: 90 % of its rate.
    double iqWindowWidth() const { return 0.9 * (double)appliedRate; }

    bool spectrumAlive() {
        if (!session) { return false; }
        const auto now = Clock::now();
        const bool available = session->spectrumConnected()
            && (now - session->lastFrame() < kFrameTimeout || now - registeredAt < kFrameTimeout + std::chrono::seconds(2));
        if (!available) {
            // MainWindow clears the provider/window directly after this check.
            // Invalidate in-flight frames and DSP markers before that clear.
            session->publishSpectrum(false);
            if (primary) { primary->setWindowLive(false); }
            for (const auto& secondary : secondaries) { secondary.feed->setWindowLive(false); }
        }
        return available;
    }

    // Spans from the default view down to the negotiated bins at 0.5 Hz, in steps of
    // sqrt(2); the zoom is continuous on the server.
    void buildLadder(double widest, int bins) {
        zoomLadder.clear();
        for (double s = widest; s >= bins * kMinBinBandwidth * 0.999; s /= std::sqrt(2.0)) { zoomLadder.push_back(s); }
    }

    void serverWaterfallTick() {
        session->setSpectrumView(sigpath::sourceManager.getTuningOffset(), gui::waterfall.getCenterFrequency(),
                                 sigpath::iqFrontEnd.getInvertIQ());
        if (providerRegistered && sigpath::iqFrontEnd.spectrumProvider() != &provider) {
            unregisterProvider();
            fellBack = true;
        }
        if (!serverWaterfall || fellBack) { return; }
        const auto now = Clock::now();
        const auto geometry = session->spectrumConfig();
        const int bins = geometry.binCount;
        const double span = bins * geometry.binBandwidth;
        if (bins <= 0 || !std::isfinite(span) || span <= 0.0) { return; }
        if (!providerRegistered) {
            if (!primaryReady || !session->spectrumConnected() || sigpath::iqFrontEnd.spectrumProvider()) { return; }
            ladderBins = 0;
            wantSpan = span;
            sentBinBandwidth = geometry.binBandwidth;
            sentCentre = lastTune.load();
            appliedSpan = -1.0;
            registeredAt = now;
            const double widest = geometry.totalBandwidth;
            defaultSpan = std::isfinite(widest) && widest > 0.0 ? widest : span;
            sigpath::iqFrontEnd.setSpectrumProvider(&provider);
            providerRegistered = true;
            session->publishSpectrum(true);
            intendedW = 0.0;
            placedWidth = iqWindowWidth();
            primary->setWindowLive(true);
            sigpath::vfoManager.setIQWindow(0.0, placedWidth);
        }
        if (bins != ladderBins) {
            buildLadder(defaultSpan, bins);
            ladderBins = bins;
        }
        if (std::fabs(span - appliedSpan) > 0.5) {
            appliedSpan = span;
            core::setDisplaySpan(span);
        }

        const double bw = std::max(kMinBinBandwidth, wantSpan / bins);
        const double centre = lastTune.load();
        const bool zoomChange = std::fabs(bw - sentBinBandwidth) > 1e-6 * bw;
        const bool panChange = std::fabs(centre - sentCentre) >= 1.0;
        if (!(zoomChange || panChange) || now - lastViewSend < kViewInterval
            || now - session->lastRateLimit() < kRateLimitBackoff) { return; }
        const bool queued = zoomChange ? session->zoom(centre, bw) : session->pan(centre, bw);
        if (queued) {
            sentBinBandwidth = bw;
            sentCentre = centre;
            lastViewSend = now;
        }
    }

    void unregisterProvider() {
        if (session) { session->publishSpectrum(false); }
        if (primary) { primary->setWindowLive(false); }
        closeAllSecondaries();
        if (!providerRegistered) { return; }
        providerRegistered = false;
        intendedW = 0.0;
        appliedSpan = -1.0;
        // MainWindow may already have withdrawn the provider and its window.
        if (sigpath::iqFrontEnd.spectrumProvider() == &provider) {
            sigpath::iqFrontEnd.setSpectrumProvider(nullptr);
            core::clearDisplaySpan();
            sigpath::vfoManager.clearIQWindow();
        }
    }

    // IQ window ---------------------------------------------------------------
    //
    // While the server waterfall is the display, the primary IQ is a window
    // at C + W placed over the VFOs (iq_window_policy.h); W is display Hz.
    // A tune is answered by a status echo in the IQ socket, and the switch
    // lands in the server's block timing two packets after it (ubersdr.md
    // section 4.2), where W is committed.

    static constexpr auto kRetuneInterval = std::chrono::milliseconds(125);  // at most 8 per second
    static constexpr double kMinHz = 10e3;
    static constexpr double kMaxHz = 30e6;
    static constexpr int kSecondaryRate = 12000;
    double hardwareOffset(double w) const { return sigpath::iqFrontEnd.getInvertIQ() ? -w : w; }

    // UI thread, while the provider is registered.
    void placeIQWindow() {
        IQWindowInput in;
        const std::string& selected = gui::waterfall.selectedVFO;
        auto add = [&in](const std::string& name, const ImGui::WaterfallVFO* v) {
            if (!sigpath::vfoManager.isVFORouted(name)) { in.passbands.emplace_back(v->lowerOffset, v->upperOffset); }
        };
        if (const ImGui::WaterfallVFO* sel = gui::waterfall.getSelectedVFO()) { add(selected, sel); }
        for (auto const& [name, v] : gui::waterfall.vfos) {
            if (name != selected) { add(name, v); }
        }
        in.currentOffset = intendedW;
        in.width = iqWindowWidth();
        in.margin = 0.1 * in.width;
        // The window inside the receiver's range (0-30 MHz, 10 kHz kept off DC).
        const double centre = lastTune.load();
        const double lo = kMinHz + in.width / 2.0 - centre;
        const double hi = kMaxHz - in.width / 2.0 - centre;
        const bool invert = sigpath::iqFrontEnd.getInvertIQ();
        in.minOffset = invert ? -hi : lo;
        in.maxOffset = invert ? -lo : hi;
        const double w = chooseIQWindow(in);
        if (std::fabs(w - intendedW) >= 1.0 || in.width != placedWidth) {
            intendedW = w;
            placedWidth = in.width;
            sigpath::vfoManager.setIQWindow(w, in.width);
        }
    }

    void sendPrimaryTune(Clock::time_point now) {
        if (!primary || now - lastTuneSend < kRetuneInterval) { return; }
        const double w = providerRegistered ? intendedW : 0.0;
        const double target = std::round(lastTune.load() + hardwareOffset(w));
        if (std::fabs(target - sentTuneFreq) < 0.5) { return; }
        if (primary->tune(target, w, now)) {
            sentTuneFreq = target;
            lastTuneSend = now;
        }
    }

    struct Secondary {
        int slot;
        std::string vfo;
        std::shared_ptr<ubersdr::IqStream> feed;
        double intendedW;
        double sentFreq;
        Clock::time_point lastSend;
        int appliedRate = 0; // Zero until the graph owner routes the first IQ.
    };

    struct SecondaryWorker {
        SessionWorker worker;
        std::weak_ptr<ubersdr::IqStream> latest;
    };

    static std::map<int, std::unique_ptr<SecondaryWorker>>& secondaryWorkers() {
        // A removed instance may still have secondary connections closing.
        static auto* const workers = new std::map<int, std::unique_ptr<SecondaryWorker>>;
        return *workers;
    }

    static double secondaryWidth(int rate = kSecondaryRate) { return 0.9 * rate; }

    int freeSlot() const {
        const auto* admission = session->admission();
        for (int slot = 1; slot < admission->vfos; ++slot) {
            if (slotRefusals.count(slot)) { continue; }
            const auto inUse = std::find_if(secondaries.begin(), secondaries.end(), [slot](const auto& secondary) {
                return secondary.slot == slot;
            });
            if (inUse == secondaries.end()) { return slot; }
        }
        return 0;
    }

    void openSecondary(int slot, const std::string& vfo, double window, Clock::time_point now) {
        const double frequency = std::round(lastTune.load() + hardwareOffset(window));
        auto stream = std::make_shared<ubersdr::IqStream>(session->endpoint(), std::make_shared<ubersdr::IqOutput>(4096),
                                                        "iq", frequency, kSecondaryRate, activeBufferMs, window, slot, vfo);
        stream->setInverted(sigpath::iqFrontEnd.getInvertIQ());
        auto& worker = secondaryWorkers()[slot];
        if (!worker) { worker = std::make_unique<SecondaryWorker>(); }
        secondaries.push_back({slot, vfo, stream, window, frequency, now});
        worker->latest = stream;
        worker->worker.submit([stream] { stream->runSecondary(); });
    }

    void closeSecondary(Secondary& secondary) {
        secondary.feed->retire();
        if (secondary.appliedRate && sigpath::vfoManager.vfoExists(secondary.vfo)) {
            sigpath::vfoManager.routeVFOInput(secondary.vfo, nullptr, 0.0);
        }
    }

    void closeAllSecondaries() {
        for (auto& secondary : secondaries) { closeSecondary(secondary); }
        secondaries.clear();
    }

    static void onVfoDelete(VFOManager::VFO* vfo, void* ctx) {
        auto& source = *static_cast<UberSDRSourceModule*>(ctx);
        auto& routes = source.secondaries;
        const auto it = std::find_if(routes.begin(), routes.end(), [vfo](const auto& secondary) {
            return secondary.vfo == vfo->getName();
        });
        if (it != routes.end()) {
            source.closeSecondary(*it);
            routes.erase(it);
        }
    }

    bool serviceSecondary(Secondary& secondary, Clock::time_point now) {
        const auto* error = secondary.feed->failure();
        if (error || secondary.feed->firstIqTimedOut(now)) {
            const std::string reason = error ? *error : "No decoded secondary IQ received";
            flog::warn("UberSDR '{}': secondary {} for '{}': {}", name, secondary.slot, secondary.vfo, reason);
            slotRefusals[secondary.slot] = reason;
            return false;
        }
        auto& vfos = sigpath::vfoManager;
        const auto vfo = gui::waterfall.vfos.find(secondary.vfo);
        if (vfo == gui::waterfall.vfos.end()) { return false; }
        const double lo = vfo->second->lowerOffset, hi = vfo->second->upperOffset;
        const double width = iqWindowWidth();
        const double halfInner = 0.4 * width;
        const int rate = secondary.feed->sampleRate();
        const double secondWidth = secondaryWidth(rate > 0 ? rate : kSecondaryRate);
        if ((lo >= intendedW - halfInner && hi <= intendedW + halfInner) || hi - lo > secondWidth) { return false; }
        if (!rate) { return true; }

        secondary.feed->setInverted(sigpath::iqFrontEnd.getInvertIQ());
        if (rate != secondary.appliedRate) {
            if (!vfos.routeVFOInput(secondary.vfo, secondary.feed->output(), rate, secondary.feed->committedWindow(), secondWidth)) {
                return false;
            }
            secondary.appliedRate = rate;
            secondary.feed->setWindowLive(true);
            secondary.feed->activate();
        }
        const double halfSecondaryInner = 0.4 * secondWidth;
        if (lo < secondary.intendedW - halfSecondaryInner || hi > secondary.intendedW + halfSecondaryInner) {
            secondary.intendedW = (lo + hi) / 2.0;
            vfos.setVFOWindow(secondary.vfo, secondary.intendedW, secondWidth);
        }
        const double target = std::round(lastTune.load() + hardwareOffset(secondary.intendedW));
        if (std::fabs(target - secondary.sentFreq) >= 0.5 && now - secondary.lastSend >= kRetuneInterval
            && secondary.feed->tune(target, secondary.intendedW, now)) {
            secondary.sentFreq = target;
            secondary.lastSend = now;
        }
        secondary.feed->commitStaleTune(now);
        return true;
    }

    void manageSecondaries(Clock::time_point now) {
        for (auto it = secondaries.begin(); it != secondaries.end(); ++it) {
            const int rateBefore = it->appliedRate;
            if (!serviceSecondary(*it, now)) {
                closeSecondary(*it);
                secondaries.erase(it);
                return;
            }
            if (it->appliedRate != rateBefore) { return; }
        }

        const double halfWidth = iqWindowWidth() / 2.0;
        for (const auto& [vfo, view] : gui::waterfall.vfos) {
            const double lo = view->lowerOffset, hi = view->upperOffset;
            const bool outside = lo < intendedW - halfWidth || hi > intendedW + halfWidth;
            if (!outside || hi - lo > 0.9 * secondaryWidth()) { continue; }
            const auto existing = std::find_if(secondaries.begin(), secondaries.end(), [&vfo = vfo](const auto& secondary) {
                return secondary.vfo == vfo;
            });
            if (existing != secondaries.end()) { continue; }
            if (const int slot = freeSlot()) { openSecondary(slot, vfo, (lo + hi) / 2.0, now); }
            return;
        }
    }

    static void start(void* ctx) {
        auto& source = *static_cast<UberSDRSourceModule*>(ctx);
        if (source.session) { return; }
        sources::playbackSession().defer();
        source.beginSession();
    }

    void beginSession() {
        activeBufferMs = bufferMs;
        fellBack = false;
        lastViewSend = {};
        slotRefusals.clear();
        status = "Connecting...";
        rememberServer(urlBuf);
        auto request = std::make_shared<ubersdr::ReceiverSession>(normaliseBaseUrl(urlBuf), passwordBuf, serverWaterfall,
                                                                  nearLossless ? kNearLosslessMarginDb : 0);
        primaryWorker().submit([request] { request->run(); });
        session = std::move(request);
    }

    void finishAdmission(const ubersdr::UberSDRClient::Admission& admission) {
        int mode = iqModeId;
        const auto allowed = [&admission](int id) {
            return std::find(admission.iqModes.begin(), admission.iqModes.end(), kIqModes[id].key) != admission.iqModes.end();
        };
        if (!admission.iqModes.empty() && !allowed(mode)) {
            mode = -1;
            for (int i = kIqModeCount - 1; i >= 0; --i) {
                if (!allowed(i)) { continue; }
                mode = i;
                if (i <= iqModeId) { break; }
            }
        }
        if (mode < 0) { failPlayback("Refused: no supported IQ mode advertised"); return; }
        openPrimary(mode);
    }

    void openPrimary(int mode) {
        if (primary) { primary->retire(); }
        const double committed = providerRegistered ? sigpath::vfoManager.committedIQWindowOffset() : 0.0;
        intendedW = committed;
        sentTuneFreq = std::round(lastTune.load() + hardwareOffset(committed));
        lastTuneSend = {};
        placedWidth = -1.0;
        primaryReady = false;
        const auto& setting = kIqModes[mode];
        primary = std::make_shared<ubersdr::IqStream>(session->endpoint(), output, setting.key, sentTuneFreq,
                                                     setting.rate, activeBufferMs, committed);
        primary->setWindowLive(providerRegistered);
        status = "Opening IQ (" + primary->mode() + ")";
        session->replacePrimary(primary);
    }

    static void stop(void* ctx) {
        static_cast<UberSDRSourceModule*>(ctx)->retireSession();
    }

    void retireSession() {
        if (!session) { return; }
        unregisterProvider();
        if (primary) { primary->retire(); primary.reset(); }
        session->cancel();
        session.reset();
        primaryReady = false;
        status = "Stopped";
    }

    void failPlayback(std::string reason) {
        sources::playbackSession().fail(reason);
        status = std::move(reason);
    }

    static void tune(double freq, void* ctx) {
        static_cast<UberSDRSourceModule*>(ctx)->lastTune = freq;
    }

    void rememberServer(const std::string& url) {
        if (url.empty()) { return; }
        recent.erase(std::remove(recent.begin(), recent.end(), url), recent.end());
        recent.insert(recent.begin(), url);
        if (recent.size() > RECENT_MAX) { recent.resize(RECENT_MAX); }
        {
            auto configAccess = config.edit();
            configAccess.set("url", url);
            configAccess.set("recent", recent);
        }
        if (auto target = remote::parseTarget(normaliseBaseUrl(url), "https")) {
            target->path.clear();
            auto entry = remote::manualEntry(remote::RemoteKind::UberSDR, *target);
            entry.tlsRequired = target->scheme == "https";
            remote::recordRecent(entry);
        }
    }

    void switchMode(int id) {
        iqModeId = id;
        config.edit().set("iqMode", std::string(kIqModes[id].key));
        if (primary && primary->mode() != kIqModes[id].key) { openPrimary(id); }
    }

    static void menuHandler(void* ctx) {
        UberSDRSourceModule* _this = (UberSDRSourceModule*)ctx;
        const bool playing = bool(_this->session);

        // The shared remote browser, UberSDR only. Its Connect stops the
        // radio first, so it stays enabled while playing.
        if (ImGui::Button(("Browse...##_ubersdr_browse_" + _this->name).c_str())) {
            remote::openBrowser(remote::RemoteKind::UberSDR);
        }
        ImGui::BeginDisabled(playing);
        ImGui::LeftLabel("Server");
        ImGui::FillWidth();
        if (ImGui::InputText(("##_ubersdr_url_" + _this->name).c_str(), _this->urlBuf, sizeof _this->urlBuf)) {
            config.edit().set("url", std::string(_this->urlBuf));
        }
        if (!_this->recent.empty()) {
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo(("##_ubersdr_recent_" + _this->name).c_str(), "Recent...")) {
                for (const auto& r : _this->recent) {
                    if (ImGui::Selectable(r.c_str(), false)) {
                        std::snprintf(_this->urlBuf, sizeof _this->urlBuf, "%s", r.c_str());
                        config.edit().set("url", r);
                    }
                }
                ImGui::EndCombo();
            }
        }
        ImGui::LeftLabel("Password");
        ImGui::FillWidth();
        if (ImGui::InputText(("##_ubersdr_password_" + _this->name).c_str(), _this->passwordBuf, sizeof _this->passwordBuf,
                             ImGuiInputTextFlags_Password)) {
            config.edit().set("password", std::string(_this->passwordBuf));
        }
        if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Stored in the module config as plain text"); }
        ImGui::EndDisabled();

        // IQ width: the admitted modes once known, all of them before.
        const auto* admission = _this->session ? _this->session->admission() : nullptr;
        ImGui::LeftLabel("IQ width");
        ImGui::FillWidth();
        if (ImGui::BeginCombo(("##_ubersdr_iqmode_" + _this->name).c_str(), kIqModes[_this->iqModeId].label)) {
            for (int i = 0; i < kIqModeCount; i++) {
                const bool ok = !admission || admission->iqModes.empty()
                    || std::find(admission->iqModes.begin(), admission->iqModes.end(), kIqModes[i].key) != admission->iqModes.end();
                if (ImGui::Selectable(kIqModes[i].label, i == _this->iqModeId, ok ? 0 : ImGuiSelectableFlags_Disabled)) {
                    _this->switchMode(i);
                }
            }
            ImGui::EndCombo();
        }

        ImGui::BeginDisabled(playing);
        int quality = _this->nearLossless ? 0 : 1;
        ImGui::LeftLabel("IQ quality");
        ImGui::FillWidth();
        if (ImGui::Combo(("##_ubersdr_quality_" + _this->name).c_str(), &quality, "Near-lossless\0Lossless\0")) {
            _this->nearLossless = quality == 0;
            config.edit().set("nearLossless", _this->nearLossless);
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Near-lossless rounds the IQ about %d dB below the band noise.\n"
                              "It roughly halves the traffic on shortwave and saves less\n"
                              "beside strong broadcast stations.", kNearLosslessMarginDb);
        }
        if (ImGui::Checkbox(("Server waterfall##_ubersdr_wf_" + _this->name).c_str(), &_this->serverWaterfall)) {
            config.edit().set("serverWaterfall", _this->serverWaterfall);
        }
        ImGui::EndDisabled();

        int ms = _this->bufferMs;
        ImGui::LeftLabel("Buffer (ms)");
        ImGui::FillWidth();
        if (ImGui::SliderInt(("##_ubersdr_buffer_" + _this->name).c_str(), &ms, BUFFER_MS_MIN, BUFFER_MS_MAX)) {
            _this->bufferMs = ms;
            config.edit().set("bufferMs", ms);
        }
        if (playing && ms != _this->activeBufferMs) { ImGui::TextUnformatted("Buffer change applies on the next Play."); }

        ImGui::TextWrapped("Status: %s", _this->status.c_str());
        if (_this->primary && _this->primaryReady) {
            const auto& primary = *_this->primary;
            ImGui::Text("%s at %d S/s, arrival %.0f %%, power %.1f dBFS", primary.mode().c_str(), primary.sampleRate(),
                        100.0f * primary.arrivalRatio(), primary.power());
            if (admission && admission->maxSessionS > 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - _this->session->admittedAt());
                const int left = admission->maxSessionS - static_cast<int>(elapsed.count());
                ImGui::Text("Session time left: %d min", std::max(0, left) / 60);
            }
            for (const auto& secondary : _this->secondaries) {
                if (secondary.appliedRate) {
                    ImGui::Text("%s: own IQ stream at %d S/s (VFO %d)", secondary.vfo.c_str(), secondary.appliedRate, secondary.slot);
                }
                else { ImGui::Text("%s: opening VFO %d", secondary.vfo.c_str(), secondary.slot); }
            }
            for (const auto& [slot, reason] : _this->slotRefusals) {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "VFO %d refused: %s", slot, reason.c_str());
            }
            if (primary.linkSlow() && _this->iqModeId > 0) {
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.2f, 1.0f), "Link too slow for %s", kIqModes[_this->iqModeId].label);
                if (ImGui::Button(("Use " + std::string(kIqModes[_this->iqModeId - 1].label) + "##_ubersdr_down").c_str())) {
                    _this->switchMode(_this->iqModeId - 1);
                }
            }
        }
    }

    std::string name;
    bool enabled = true;

    std::shared_ptr<ubersdr::ReceiverSession> session;
    std::shared_ptr<ubersdr::IqStream> primary;
    const std::shared_ptr<ubersdr::IqOutput> output = std::make_shared<ubersdr::IqOutput>(8192);
    SourceManager::SourceHandler handler{};
    bool primaryReady = false;
    std::string status = "Not connected";

    char urlBuf[512] = "";
    char passwordBuf[256] = "";
    int iqModeId = 0;
    bool serverWaterfall = true;
    bool nearLossless = true;
    std::vector<std::string> recent;
    int bufferMs = 150;
    int activeBufferMs = 150;
    int appliedRate = 48000;
    std::atomic<double> lastTune{7100000.0};

    Provider provider;
    bool providerRegistered = false;
    bool fellBack = false;
    std::vector<double> zoomLadder;
    double sentBinBandwidth = 0.0;
    double sentCentre = 0.0;
    double appliedSpan = -1.0;
    double defaultSpan = 0.0;
    double wantSpan = 0.0;
    int ladderBins = 0;
    Clock::time_point lastViewSend{};
    Clock::time_point registeredAt{};

    double intendedW = 0.0;
    double placedWidth = -1.0;
    double sentTuneFreq = 0.0;
    Clock::time_point lastTuneSend{};

    std::vector<Secondary> secondaries;
    std::map<int, std::string> slotRefusals;
    EventHandler<VFOManager::VFO*> vfoDeleteHandler;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["url"] = "";
    def["password"] = "";
    def["iqMode"] = "iq48";
    def["bufferMs"] = 150;
    def["serverWaterfall"] = true;
    def["nearLossless"] = true;
    def["recent"] = json::array();
    config.setPath(core::args["root"].s() + "/ubersdr_source_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new UberSDRSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (UberSDRSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    for (auto& [name, entry] : core::moduleManager.instances) {
        if (entry.module.info == &_INFO_) { static_cast<UberSDRSourceModule*>(entry.instance)->shutdownReceiver(); }
    }
    UberSDRSourceModule::waitForShutdown();
    config.shutdown();
}
