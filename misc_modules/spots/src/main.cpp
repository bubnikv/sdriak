#include <cstdio>
#include <cmath>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>
#include <utility>
#include <utils/session_worker.h>
#include <signal_path/signal_path.h>
#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/tuner.h>
#include <gui/style.h>
#include <core.h>
#include <config.h>
#include "spot_labels.h"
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

struct SpotSource {
    std::string name;
    std::string label;
    ImU32 color;
    SpotSession::Factory factory;
    bool enabled = false;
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

        gui::SpectrumLabelStyle style;
        style.markTuned = true;
        waterfallLabels.setStyle(style);
        waterfallLabels.beforeLayout = [this](const gui::SpectrumView& view) { updateLabels(view); };
        waterfallLabels.onClick = [this](uint64_t id) {
            if (id >= displayedSpots.size()) { return; }
            tuner::tune(tuner::TUNER_MODE_NORMAL, sigpath::tuningModel.selectedVfo(), displayedSpots[id].spot.frequency);
        };
        waterfallLabels.onTooltip = [this](uint64_t id) {
            if (id >= displayedSpots.size()) { return gui::SpectrumLabelTooltip{}; }
            return spotTooltip(displayedSpots[id].spot, std::chrono::system_clock::now());
        };

        gui::menu.registerEntry(name, menuHandler, this, NULL);
    }

    ~SpotsModule() {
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
        waterfallLabels.setLabels({});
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

    // In every frame. Asks for the spots of the view and shows those that came.
    void updateLabels(const gui::SpectrumView& view) {
        if (!session) { return; }
        const auto lifetime = std::chrono::minutes(spotLifetime);
        const SpotSession::ViewRange range{view.low, view.high, lifetime};
        if ((!lastRange || !(*lastRange == range)) && session->requestView(range)) { lastRange = range; }
        if (session->takeView(displayedSpots)) { labelsChanged = true; }

        const auto now = std::chrono::system_clock::now();
        if (!labelsChanged && !(labelExpiry && *labelExpiry < now)) { return; }
        labelsChanged = false;
        auto made = makeSpotLabels(displayedSpots, lifetime, now, [this](const SpotSession::Entry& entry) -> std::optional<uint32_t> {
            const auto& source = spotSources[entry.source];
            if (!source.enabled || entry.visibility != sourceStates[entry.source].visibility) { return {}; }
            return source.color;
        });
        labelExpiry = made.expiry;
        waterfallLabels.setLabels(std::move(made.labels));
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
            _this->labelsChanged = true;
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
                    _this->labelsChanged = true;
                    config.edit().section(_this->name, "sources", source.name).set("color", source.color);
                }

                ImGui::TableSetColumnIndex(2);
                std::string enableId = "##_spots_" + source.name + _this->name;
                if (ImGui::Checkbox(enableId.c_str(), &source.enabled)) {
                    config.edit().section(_this->name, "sources", source.name).set("enabled", source.enabled);
                    if (!source.enabled) { ++_this->sourceStates[i].visibility; }
                    _this->labelsChanged = true;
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

    std::string name;
    bool enabled = true;
    bool running = false;

    int spotLifetime = 30; // don't display stuff older than this in minutes
    int maxSpotLifetime = 240; // drop spots older than this in minutes

    bool autoStart = false;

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
    bool labelsChanged = false; // the settings or displayedSpots
    std::optional<std::chrono::system_clock::time_point> labelExpiry;
    gui::SpectrumLabelLayer waterfallLabels{gui::SpectrumLabelRank::Spots};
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
