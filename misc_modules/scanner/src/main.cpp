#include <imgui.h>
#include <core.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/menus/source.h>
#include <gui/style.h>
#include <gui/ui_dispatcher.h>
#include <gui/ui_timer.h>
#include <gui/widgets/narrow_iq_notice.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <utils/session_worker.h>
#include "scan_search.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>

SDRPP_MOD_INFO{
    /* Name:            */ "scanner",
    /* Description:     */ "Frequency scanner for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

class ScannerModule : public ModuleManager::Instance {
public:
    explicit ScannerModule(std::string name) : name(std::move(name)) {
        if (core::args["server"].b()) { return; }
        gui::menu.registerEntry(this->name, menuHandler, this, NULL);
        sources::playbackSession().onPlayingChanged.bindHandler(&playHandler);
        sigpath::vfoManager.onVfoDeleted.bindHandler(&vfoDeletedHandler);
        attached = true;
    }

    ~ScannerModule() {
        stop();
        if (!attached) { return; }
        sigpath::vfoManager.onVfoDeleted.unbindHandler(&vfoDeletedHandler);
        sources::playbackSession().onPlayingChanged.unbindHandler(&playHandler);
        gui::menu.removeEntry(name);
    }

    void postInit() {}

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
        stop();
    }

    bool isEnabled() {
        return enabled;
    }

private:
    using Clock = scanner::Clock;
    static constexpr int MaxBins = 16384;
    static constexpr auto ScanPeriod = std::chrono::milliseconds(100);
    // Shorter than a frame at 60 Hz: with frames, each one checks the scan.
    static constexpr auto TickInterval = std::chrono::milliseconds(15);

    struct Target {
        double frequency;
        double viewStart;
        double viewWidth;
        double bandwidth;

        bool matches(const Target& other) const {
            return frequency == other.frequency && viewStart == other.viewStart &&
                   viewWidth == other.viewWidth && bandwidth == other.bandwidth;
        }
    };

    // The worker receives only copied values. The result is written before
    // publishing ready and stays immutable until the owner consumes it.
    struct SearchJob {
        SearchJob(scanner::Settings settings, scanner::Reception reception, Target target, double current,
                  bool up, bool forceDirection)
            : settings(settings), reception(reception), target(target), current(current), up(up),
              forceDirection(forceDirection) {}

        scanner::Decision search(int size, Clock::time_point capturedAt) const {
            return scanner::search(settings, {bins.data(), size, target.viewStart, target.viewWidth,
                                               target.bandwidth, capturedAt},
                                   reception, current, up, forceDirection);
        }

        scanner::Settings settings;
        scanner::Reception reception;
        Target target;
        double current;
        bool up;
        bool forceDirection;
        std::array<float, MaxBins> bins;
        scanner::Decision result;
        std::atomic<bool> cancelled{false};
        std::atomic<bool> ready{false};
    };

    static void menuHandler(void* ctx) {
        ScannerModule* _this = (ScannerModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;
        const bool running = _this->running;
        auto& settings = _this->settings;

        ImGui::NarrowIQNotice();
        if (running) { ImGui::BeginDisabled(); }
        ImGui::LeftLabel("Start");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##start_freq_scanner", &settings.start, 100.0, 100000.0, "%0.0f")) {
            settings.start = round(settings.start);
        }
        ImGui::LeftLabel("Stop");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##stop_freq_scanner", &settings.stop, 100.0, 100000.0, "%0.0f")) {
            settings.stop = round(settings.stop);
        }
        ImGui::LeftLabel("Interval");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##interval_scanner", &settings.interval, 100.0, 100000.0, "%0.0f")) {
            settings.interval = round(settings.interval);
        }
        ImGui::LeftLabel("Passband Ratio (%)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputDouble("##pb_ratio_scanner", &settings.passbandRatio, 1.0, 10.0, "%0.0f")) {
            settings.passbandRatio = std::clamp(round(settings.passbandRatio), 1.0, 100.0);
        }
        ImGui::LeftLabel("Tuning Time (ms)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::InputInt("##tuning_time_scanner", &_this->tuningTime, 100, 1000)) {
            _this->tuningTime = std::clamp<int>(_this->tuningTime, 100, 10000.0);
        }
        ImGui::LeftLabel("Linger Time (ms)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        int lingerTime = static_cast<int>(settings.linger.count());
        if (ImGui::InputInt("##linger_time_scanner", &lingerTime, 100, 1000)) {
            settings.linger = std::chrono::milliseconds(std::clamp(lingerTime, 100, 10000));
        }
        if (running) { ImGui::EndDisabled(); }

        ImGui::LeftLabel("Level");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::SliderFloat("##scanner_level", &settings.level, -150.0, 0.0)) {
            _this->cancelSearch();
        }

        ImGui::BeginTable(("scanner_bottom_btn_table" + _this->name).c_str(), 2, 0, ImVec2(ImGui::BeginActionRow(), 0));
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        if (ImGui::Button(("<<##scanner_back_" + _this->name).c_str(), ImVec2(ImGui::GetContentRegionAvail().x, 0))) {
            _this->setDirection(false);
        }
        ImGui::TableSetColumnIndex(1);
        if (ImGui::Button((">>##scanner_forw_" + _this->name).c_str(), ImVec2(ImGui::GetContentRegionAvail().x, 0))) {
            _this->setDirection(true);
        }
        ImGui::EndTable();

        if (!running) {
            const bool valid = settings.valid();
            ImGui::BeginDisabled(!_this->enabled || !valid || sigpath::tuningModel.selectedVfo().empty());
            const bool startPressed = ImGui::ActionButton("Start##scanner_start");
            ImGui::EndDisabled();
            if (startPressed) {
                _this->start();
            }
            ImGui::TextUnformatted(valid ? "Status: Idle" : "Set a valid frequency range and interval.");
        }
        else {
            if (ImGui::ActionButton("Stop##scanner_start")) {
                _this->stop();
            }
            if (Clock::now() < _this->settledAt) {
                ImGui::TextColored(ImVec4(0, 1, 1, 1), "Status: Tuning");
            }
            else if (_this->reception.receiving) {
                ImGui::TextColored(ImVec4(0, 1, 0, 1), "Status: Receiving");
            }
            else {
                ImGui::TextColored(ImVec4(1, 1, 0, 1), "Status: Scanning");
            }
        }
    }

    std::optional<Target> selectedTarget() const {
        if (sigpath::tuningModel.selectedVfo() != vfoName || sourcemenu::selectedSourceName() != sourceName) { return {}; }
        const auto* selected = sigpath::tuningModel.findVfo(vfoName);
        if (!selected) { return {}; }
        const VfoState& vfo = selected->state();
        const double center = sigpath::tuningModel.centerFrequency();
        const double width = gui::waterfall.getViewBandwidth();
        const double start = center + gui::waterfall.getViewOffset() - width / 2;
        const double frequency = center + vfo.offset;
        if (!std::isfinite(frequency) || !std::isfinite(start) || !std::isfinite(start + width) ||
            width <= 0 || !std::isfinite(vfo.bandwidth) || vfo.bandwidth <= 0) { return {}; }
        return Target{frequency, start, width, vfo.bandwidth};
    }

    void start() {
        if (!enabled || !settings.valid()) { return; }
        vfoName = sigpath::tuningModel.selectedVfo();
        sourceName = sourcemenu::selectedSourceName();
        target = selectedTarget();
        if (vfoName.empty() || !target) { return; }
        generation = gui::uiDispatcher().generation();
        lastFFT = {};
        reception = {true, {}};
        running = true;
        tune(settings.start);
        tickTimer.start(Clock::now() + TickInterval);
    }

    void stop() {
        running = false;
        tickTimer.stop();
        reception = {};
        cancelSearch();
    }

    void cancelSearch() {
        if (!pending) { return; }
        pending->cancelled.store(true, std::memory_order_relaxed);
        pending.reset();
    }

    void setDirection(bool up) {
        cancelSearch();
        scanUp = up;
        forceDirection = true;
        reception = {};
    }

    void tune(double frequency) {
        const auto before = target;
        if (target && target->frequency != frequency) {
            tuner::tune(tuner::TUNER_MODE_NORMAL, vfoName, frequency);
        }
        current = frequency;
        target = selectedTarget();
        const bool settle = !before || !target ||
                            scanner::hopNeedsSettle({before->viewStart, before->viewWidth},
                                                    {target->viewStart, target->viewWidth},
                                                    frequency, target->bandwidth);
        // The next trace must be captured after this deadline. A retune waits
        // the tuning time even if the displayed axis held; a hop within the
        // unchanged view only needs a trace from after the hop.
        settledAt = Clock::now();
        if (settle) { settledAt += std::chrono::milliseconds(tuningTime); }
        nextSample = settledAt;
    }

    // The next frame applies the user's tuning.
    static bool inputPending() { return gui::freqSelect.frequencyChanged || gui::waterfall.centerFreqMoved; }

    // From start() to stop(), also while the window draws no frame.
    void tick() {
        tickTimer.start(Clock::now() + TickInterval);
        if (inputPending()) { return; }
        const auto observed = selectedTarget();
        if (!observed || generation != gui::uiDispatcher().generation()) { stop(); return; }
        const auto now = Clock::now();
        if (!target || !target->matches(*observed)) {
            cancelSearch();
            const bool frequencyChanged = !target || target->frequency != observed->frequency;
            target = observed;
            if (frequencyChanged && observed->frequency != current) {
                // The scanner owns the selected VFO until it stops. A manual
                // tune invalidates the spectrum, but doesn't move the scan.
                tune(current);
                return;
            }
            settledAt = std::max(settledAt, now);
        }

        if (pending) {
            apply(pending);
            return;
        }
        if (now < nextSample || now < settledAt) { return; }
        nextSample = now + ScanPeriod;

        auto job = std::make_shared<SearchJob>(settings, reception, *target, current, scanUp, forceDirection);
        Clock::time_point capturedAt;
        const int size = gui::waterfall.tryCopyLatestFFT(job->bins.data(), MaxBins,
                                                        std::max(settledAt, lastFFT), capturedAt);
        if (size == 0) { return; }
        lastFFT = capturedAt;
        pending = job;
        worker.submit([this, job, size, capturedAt, uiGeneration = generation] {
            if (job->cancelled.load(std::memory_order_relaxed)) { return; }
            job->result = job->search(size, capturedAt);
            job->ready.store(true, std::memory_order_release);
            if (job->cancelled.load(std::memory_order_relaxed)) { return; }

            (void)gui::uiDispatcher().post([this, weak = std::weak_ptr<SearchJob>(job)] {
                // Stop and destruction cancel before releasing the owner's
                // reference. Even if the worker still holds it, stay detached.
                if (auto live = weak.lock(); live && !live->cancelled.load(std::memory_order_relaxed)) {
                    apply(live);
                }
            }, uiGeneration);
        });
    }

    void apply(std::shared_ptr<SearchJob> job) {
        // Ticks also consume a ready result if the dispatcher rejected
        // the notification. In either path only the still-pending job wins.
        if (job != pending || !job->ready.load(std::memory_order_acquire)) { return; }
        cancelSearch();
        const auto observed = selectedTarget();
        if (!observed || !observed->matches(job->target) || inputPending()) { return; }

        reception = job->result.reception;
        if (job->result.tune) {
            if (!reception.receiving) { forceDirection = false; }
            if (current != *job->result.tune) { tune(*job->result.tune); }
        }
    }

    const std::string name;
    bool enabled = true;
    bool attached = false;
    bool running = false;
    scanner::Settings settings;
    int tuningTime = 250;
    bool scanUp = true;
    bool forceDirection = false;
    scanner::Reception reception;
    double current = 0.0;
    std::string vfoName;
    std::string sourceName;
    std::optional<Target> target;
    uint64_t generation = 0;
    Clock::time_point settledAt{};
    Clock::time_point nextSample{};
    Clock::time_point lastFFT{};
    std::shared_ptr<SearchJob> pending;
    SessionWorker worker;

    gui::UiTimer tickTimer{[this] { tick(); }};
    EventHandler<bool> playHandler{
        [](bool playing, void* ctx) {
            if (!playing) { static_cast<ScannerModule*>(ctx)->stop(); }
        }, this
    };
    EventHandler<std::string> vfoDeletedHandler{
        [](std::string name, void* ctx) {
            auto& self = *static_cast<ScannerModule*>(ctx);
            if (name == self.vfoName) { self.stop(); }
        }, this
    };
};

MOD_EXPORT void _INIT_() {
    // Nothing here
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new ScannerModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (ScannerModule*)instance;
}

MOD_EXPORT void _END_() {
    // Nothing here
}
