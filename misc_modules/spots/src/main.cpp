#include <cstdio>
#include <cmath>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <utility>
#include <utils/freq_formatting.h>
#include <utils/session_worker.h>
#include <signal_path/signal_path.h>
#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <core.h>
#include <config.h>
#include "spot_session.h"
#include "sources/hamqth.h"
#include "sources/pota.h"
#include "sources/sota.h"
#include "sources/wwff.h"

SDRPP_MOD_INFO{
    /* Name:            */ "spots",
    /* Description:     */ "Display spots on the band chart",
    /* Author:          */ "gerner",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ -1
};

bool almost_equal(double a, double b, double epsilon=1.0) {
    return std::abs(a-b) < epsilon;
}

std::string format_duration(std::chrono::system_clock::duration duration) {
    const size_t bufsize = 128;
    char buf[bufsize];
    long long sec = std::chrono::duration_cast<std::chrono::seconds>(duration).count();
    if (sec < 0) { sec = 0; }
    if (sec < 60) {
        snprintf(buf, bufsize, "%llds", sec);
    } else if (sec < 3600) {
        snprintf(buf, bufsize, "%lldm %02llds", sec/60, sec%60);
    } else if (sec < 24*3600) {
        snprintf(buf, bufsize, "%lldh %02lldm", sec/3600, (sec%3600)/60);
    } else {
        snprintf(buf, bufsize, "%lldd", sec/(24*3600));
    }
    return std::string(buf);
}

struct SpotSource {
    std::string name;
    std::string label;
    ImU32 color;
    SpotSession::Factory factory;
    bool enabled = false;
};

struct WaterfallLabel {
    size_t index;
    ImVec2 rectMin;
    ImVec2 rectMax;
};

namespace {
    class SpotRetirement {
    public:
        void retire(std::unique_ptr<SpotSession> session) {
            session->retire();
            {
                std::lock_guard lock(mutex);
                pending.push_back(std::move(session));
            }
            worker.submit([this] { drain(); });
        }

        void finish() {
            std::unique_lock lock(mutex);
            idle.wait(lock, [this] { return pending.empty() && !joining; });
        }

    private:
        void drain() {
            std::vector<std::unique_ptr<SpotSession>> batch;
            {
                std::lock_guard lock(mutex);
                batch.swap(pending);
                joining = !batch.empty();
            }
            batch.clear();
            {
                std::lock_guard lock(mutex);
                joining = false;
            }
            idle.notify_all();
        }

        std::mutex mutex;
        std::condition_variable idle;
        std::vector<std::unique_ptr<SpotSession>> pending;
        bool joining = false;
        SessionWorker worker;
    };

    SpotRetirement& spotRetirement() {
        static auto* const retirement = new SpotRetirement;
        return *retirement;
    }
}

ConfigManager config;

class SpotsModule : public ModuleManager::Instance {
public:
    SpotsModule(std::string name) {
        this->name = name;
        waterfallLabels.reserve(SpotSession::MaxCandidates);

        {
            auto configAccess = config.edit();
            ConfigManager::EditSection inst = configAccess.section(name);
            inst.ensure("sources", json::object());

            // Read then write back the clamped values, so a hand-edited lifetime
            // pair is repaired in the file rather than only in memory.
            autoStart = inst.value("autoStart", false);
            spotLifetime = std::max(1, inst.value("spotLifetime", 30));
            maxSpotLifetime = std::max(spotLifetime, inst.value("maxSpotLifetime", 240));
            inst.set("autoStart", autoStart);
            inst.set("spotLifetime", spotLifetime);
            inst.set("maxSpotLifetime", maxSpotLifetime);
        }

        fftRedrawHandler.ctx = this;
        fftRedrawHandler.handler = fftRedraw;
        inputHandler.ctx = this;
        inputHandler.handler = fftInput;

        gui::menu.registerEntry(name, menuHandler, this, NULL);
        gui::waterfall.onFFTRedraw.bindHandler(&fftRedrawHandler);
        gui::waterfall.onInputProcess.bindHandler(&inputHandler);
    }

    ~SpotsModule() {
        gui::waterfall.onFFTRedraw.unbindHandler(&fftRedrawHandler);
        gui::waterfall.onInputProcess.unbindHandler(&inputHandler);
        gui::menu.removeEntry(name);
        retire();
    }

    void postInit() {
        {
            auto configAccess = config.edit();
            ConfigManager::EditSection sources = configAccess.section(name, "sources");
            for (auto& source : spotSources) {
                auto section = sources.section(source.name);
                source.enabled = section.value("enabled", false);
                source.color = section.value("color", source.color);
                section.set("enabled", source.enabled);
                section.set("color", source.color);
            }
        }

        SpotSession::Factories factories;
        for (size_t i = 0; i < spotSources.size(); ++i) { factories[i] = spotSources[i].factory; }
        session = std::make_unique<SpotSession>(std::move(factories), std::chrono::minutes(maxSpotLifetime));
        if (autoStart) { start(); }
    }

    void start() {
        if (running || !session) { return; }
        running = true;
        updateSources();
    }

    void stop() {
        if (!running) { return; }
        running = false;
        updateSources();
    }

    void retire() {
        running = false;
        if (session) { spotRetirement().retire(std::move(session)); }
    }

    void enable() {
        enabled = true;
    }

    void disable() {
        stop();
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    void updateSources() {
        for (size_t i = 0; i < spotSources.size(); ++i) {
            const bool listen = running && spotSources[i].enabled;
            auto& state = sourceStates[i];
            if (state.listening != listen) {
                state.listening = listen;
                ++state.run;
            }
        }
        if (session) { session->setSources(sourceStates); }
    }

    bool spotVisible(const SpotSession::Entry& entry, std::chrono::system_clock::time_point oldest) const {
        return spotSources[entry.source].enabled && entry.visibility == sourceStates[entry.source].visibility &&
               entry.spot.spotTime >= oldest;
    }

    static void menuHandler(void* ctx) {
        SpotsModule* _this = (SpotsModule*)ctx;
        float menuWidth = ImGui::GetContentRegionAvail().x;

        std::string autoStartId = "Listen on startup##_spots_auto_lst_" + _this->name;
        if (ImGui::Checkbox(autoStartId.c_str(), &_this->autoStart)) {
            config.edit().section(_this->name).set("autoStart", _this->autoStart);
        }

        ImGui::LeftLabel("Spot Lifetime (min)");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::SliderInt(("##_spots_spotlifetime_" + _this->name).c_str(), &_this->spotLifetime, 1, _this->maxSpotLifetime)) {
            config.edit().section(_this->name).set("spotLifetime", _this->spotLifetime);
        }

        // The enable checkbox is a FrameHeight square (font height plus frame
        // padding); size its fixed column from that, not the bare line height.
        ImVec2 cellpad = ImGui::GetStyle().CellPadding;
        float checkboxSize = ImGui::GetFrameHeight();

        if (ImGui::BeginTable("Spots Source Table", 3)) {
            ImGui::TableSetupColumn("Source");
            ImGui::TableSetupColumn("Color");
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, checkboxSize + cellpad.x);
            ImGui::TableSetupScrollFreeze(3, 1);
            ImGui::TableHeadersRow();

            for (size_t i = 0; i < _this->spotSources.size(); ++i) {
                auto& source = _this->spotSources[i];
                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(source.label.c_str());

                ImGui::TableSetColumnIndex(1);
                ImVec4 color = ImGui::ColorConvertU32ToFloat4(source.color);
                std::string colorId = "##_spots_color_" + source.name + _this->name;
                if (ImGui::ColorEdit4(colorId.c_str(), (float*)&color, ImGuiColorEditFlags_NoInputs)) {
                    source.color = ImGui::ColorConvertFloat4ToU32(color);
                    config.edit().section(_this->name, "sources", source.name).set("color", source.color);
                }

                ImGui::TableSetColumnIndex(2);
                std::string enableId = "##_spots_" + source.name + _this->name;
                if (ImGui::Checkbox(enableId.c_str(), &source.enabled)) {
                    config.edit().section(_this->name, "sources", source.name).set("enabled", source.enabled);
                    if (!source.enabled) { ++_this->sourceStates[i].visibility; }
                    _this->updateSources();
                }
            }
            ImGui::EndTable();
        }

        //start/stop server
        std::string stopId = "Stop##_spots_stop_" + _this->name;
        std::string startId = "Start##_spots_stop_" + _this->name;
        if (_this->running && ImGui::ActionButton(stopId.c_str())) {
            _this->stop();
        }
        else if (!_this->running && ImGui::ActionButton(startId.c_str())) {
            _this->start();
        }

        ImGui::TextUnformatted("Status:");
        ImGui::SameLine();

        if(_this->running) {
            ImGui::TextColored(ImVec4(0.0, 1.0, 0.0, 1.0), "Running");
        } else {
            ImGui::TextUnformatted("Idle");
        }
    }

    static void fftRedraw(ImGui::WaterFall::FFTRedrawArgs args, void* ctx) {
        auto& module = *static_cast<SpotsModule*>(ctx);
        module.waterfallLabels.clear();
        if (!module.session) { return; }

        const auto lifetime = std::chrono::minutes(module.spotLifetime);
        const SpotSession::ViewRange range{args.lowFreq, args.highFreq, lifetime};
        if ((!module.lastRange || !(*module.lastRange == range)) && module.session->requestView(range)) {
            module.lastRange = range;
        }
        module.session->takeView(module.displayedSpots);
        const auto oldest = std::chrono::system_clock::now() - lifetime;

        std::array<float, 8> laneEnds;
        laneEnds.fill(-std::numeric_limits<float>::infinity());
        const float laneHeight = ImGui::GetTextLineHeight() + 2;
        const double tunedFreq = sigpath::tuningModel.centerFrequency() + sigpath::vfoManager.getOffset(sigpath::tuningModel.selectedVfo());
        for (size_t i = 0; i < module.displayedSpots.size(); ++i) {
            const auto& entry = module.displayedSpots[i];
            const auto& spot = entry.spot;
            if (!module.spotVisible(entry, oldest) || spot.frequency < range.low || spot.frequency > range.high) { continue; }

            const float x = args.min.x + static_cast<float>(std::round((spot.frequency - range.low) * args.freqToPixelRatio));
            const ImVec2 nameSize = ImGui::CalcTextSize(spot.label.c_str());
            const float halfWidth = nameSize.x / 2 + 5;
            const float left = x - halfWidth;
            const float right = x + halfWidth;
            auto lane = std::find_if(laneEnds.begin(), laneEnds.end(), [left](float edge) { return left - 2 >= edge; });
            if (lane == laneEnds.end()) { continue; }
            *lane = right;
            const float y = args.min.y + (lane - laneEnds.begin()) * laneHeight;
            const ImU32 bgColor = module.spotSources[entry.source].color;

            args.window->DrawList->AddLine(ImVec2(x, y), ImVec2(x, args.max.y), bgColor);
            const ImVec2 rectMin(left, y);
            const ImVec2 rectMax(right, y + nameSize.y);
            const ImVec2 visibleMin(std::clamp(left, args.min.x, args.max.x), rectMin.y);
            const ImVec2 visibleMax(std::clamp(right, args.min.x, args.max.x), rectMax.y);
            if (visibleMax.x <= visibleMin.x) { continue; }

            module.waterfallLabels.push_back({i, rectMin, rectMax});
            if (almost_equal(tunedFreq, spot.frequency)) {
                args.window->DrawList->AddRectFilledMultiColor(visibleMin, visibleMax, bgColor, bgColor, module.spotBgColorSelected, bgColor);
            } else {
                args.window->DrawList->AddRectFilled(visibleMin, visibleMax, bgColor);
            }
            args.window->DrawList->AddText(ImVec2(x - nameSize.x / 2, y), module.spotTextColor, spot.label.c_str());
        }
    }

    // stuff to check if we click on a label on the waterfall
    // inspired by freuqency_manager module
    bool mouseAlreadyDown = false;
    bool mouseClickedInLabel = false;
    static void fftInput(ImGui::WaterFall::InputHandlerArgs args, void* ctx) {
        SpotsModule* _this = (SpotsModule*)ctx;
        if (_this->mouseClickedInLabel) {
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                _this->mouseClickedInLabel = false;
            }
            gui::waterfall.inputHandled = true;
            return;
        }

        const Spot* hovered = nullptr;
        const auto oldest = std::chrono::system_clock::now() - std::chrono::minutes(_this->spotLifetime);
        for (const auto& label : _this->waterfallLabels) {
            const auto& entry = _this->displayedSpots[label.index];
            if (!_this->spotVisible(entry, oldest)) { continue; }
            const ImVec2 left(std::clamp(label.rectMin.x, args.fftRectMin.x, args.fftRectMax.x), label.rectMin.y);
            const ImVec2 right(std::clamp(label.rectMax.x, args.fftRectMin.x, args.fftRectMax.x), label.rectMax.y);
            if (left.x < right.x && ImGui::IsMouseHoveringRect(left, right)) {
                hovered = &entry.spot;
                break;
            }
        }

        // Check if mouse was already down
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !hovered) {
            _this->mouseAlreadyDown = true;
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            _this->mouseAlreadyDown = false;
            _this->mouseClickedInLabel = false;
        }

        // If yes, cancel
        if (_this->mouseAlreadyDown || !hovered) { return; }

        gui::waterfall.inputHandled = true;

        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            _this->mouseClickedInLabel = true;
            tuner::tune(tuner::TUNER_MODE_NORMAL, sigpath::tuningModel.selectedVfo(), hovered->frequency);
        }

        ImGui::BeginTooltip();
        ImGui::TextUnformatted(hovered->label.c_str());
        ImGui::Separator();
        ImGui::Text("Frequency: %s", utils::formatFreq(hovered->frequency).c_str());
        ImGui::Text("Location: %s", hovered->location.c_str());
        ImGui::Text("Spotter: %s", hovered->spotter.c_str());
        std::string lastSpotted = format_duration(std::chrono::system_clock::now() - hovered->spotTime) + " ago";
        ImGui::Text("Last spotted: %s", lastSpotted.c_str());
        ImGui::Text("Comment: %s", hovered->comment.c_str());
        ImGui::EndTooltip();
    }

    std::string name;
    bool enabled = true;
    bool running = false;

    int spotLifetime = 30; // don't display stuff older than this in minutes
    int maxSpotLifetime = 240; // drop spots older than this in minutes
    ImU32 spotBgColorSelected = IM_COL32(0xFB, 0xAF, 0x00, 255);
    ImU32 spotTextColor = IM_COL32(0, 0, 0, 255);

    bool autoStart = false;

    EventHandler<ImGui::WaterFall::FFTRedrawArgs> fftRedrawHandler;
    EventHandler<ImGui::WaterFall::InputHandlerArgs> inputHandler;

    std::array<SpotSource, SpotSession::SourceCount> spotSources{{
        {"hamqth", "HamQTH ClusterDX", IM_COL32(0x9F, 0xBB, 0xCC, 255), [] { return std::make_unique<HamQTHProvider>(); }},
        {"pota", "POTA.app spots", IM_COL32(0xCF, 0xFD, 0xBC, 255), [] { return std::make_unique<POTAProvider>(); }},
        {"sota", "SOTAwatch spots", IM_COL32(0xF9, 0x57, 0x38, 255), [] { return std::make_unique<SOTAProvider>(); }},
        {"wwff", "WWFF spots", IM_COL32(0x29, 0x73, 0x73, 255), [] { return std::make_unique<WWFFProvider>(); }}
    }};
    SpotSession::Sources sourceStates{};
    std::unique_ptr<SpotSession> session;
    std::optional<SpotSession::ViewRange> lastRange;
    SpotSession::View displayedSpots;
    std::vector<WaterfallLabel> waterfallLabels;
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/spots_config.json");
    config.load(json::object());
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new SpotsModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (SpotsModule*)instance;
}

MOD_EXPORT void _END_() {
    for (auto& [name, entry] : core::moduleManager.instances) {
        if (entry.module.info == &_INFO_) { static_cast<SpotsModule*>(entry.instance)->retire(); }
    }
    spotRetirement().finish();
    config.shutdown();
}
