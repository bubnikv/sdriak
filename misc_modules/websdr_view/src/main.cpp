
#ifdef _WIN32
#define _WINSOCKAPI_ // stops windows.h including winsock.h
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif

#include "gui/remote/browser.h"
#include "gui/brown/small_waterfall.h"

#include <imgui.h>
#include <module.h>
#include <gui/app_suspension.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <gui/ui_timer.h>
#include <gui/widgets/simple_widgets.h>
#include <core.h>
#include <config.h>
#include <gui/widgets/waterfall.h>
#include <utils/proto/kiwisdr.h>
#include <utils/session_worker.h>
#include "receiver_audio.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>

#define MAX_COMMAND_LENGTH 8192

SDRPP_MOD_INFO{
        /* Name:            */ "websdr_view",
        /* Description:     */ "View Multiple Websdr",
        /* Author:          */ "San",
        /* Version:         */ 0, 1, 0,
        /* Max instances    */ -1
};

ConfigManager config;

namespace {
    class ReceiverRetirement {
    public:
        void retire(std::unique_ptr<KiwiSDRClient> client) {
            client->requestStop();
            {
                std::lock_guard lock(mutex);
                pending.push_back(std::move(client));
            }
            // A later notification can replace this one. Each client stays
            // in the batch until the worker has joined and released it.
            worker.submit([this] { drain(); });
        }

        void finish() {
            std::unique_lock lock(mutex);
            idle.wait(lock, [this] { return pending.empty() && !retiring; });
        }

    private:
        void drain() {
            std::vector<std::unique_ptr<KiwiSDRClient>> batch;
            {
                std::lock_guard lock(mutex);
                batch.swap(pending);
                retiring = !batch.empty();
            }
            batch.clear();
            {
                std::lock_guard lock(mutex);
                retiring = false;
            }
            idle.notify_all();
        }

        std::mutex mutex;
        std::condition_variable idle;
        std::vector<std::unique_ptr<KiwiSDRClient>> pending;
        bool retiring = false;
        SessionWorker worker;
    };

    ReceiverRetirement& receiverRetirement() {
        static auto* const retirement = new ReceiverRetirement;
        return *retirement;
    }
}

class ReportsMonitorModule : public ModuleManager::Instance {

    bool intlSupport;
    bool mouseWheel;
    bool zoomSave;
    remote::RemoteBrowser selector;

public:
    struct SingleReceiver {
        using Clock = std::chrono::steady_clock;

        std::string id;
        std::string url;
        std::string loc;
        std::string bottomWindowName;
        std::unique_ptr<KiwiSDRClient> client;
        std::unique_ptr<SubWaterfall> wf;
        bool started = false;
        Clock::time_point startTime;
        ReportsMonitorModule *mod;
        std::optional<double> lastTunedFrequency;
        std::shared_ptr<ReceiverAudio> audio;
        // Frees the receiver's slot on time, also while no frame is drawn.
        gui::UiTimer timeLimit{[this] { stop(); }};

        explicit SingleReceiver(const std::string &id, const std::string &url, const std::string &loc, ReportsMonitorModule *mod) : id(id), url(url), loc(loc), mod(mod) {
            bottomWindowName = "SingleReceiver:" + url;
        }


        ~SingleReceiver() {
            stop();
        }

        void start() {
            if (started) { return; }
            audio = std::make_shared<ReceiverAudio>();
            client = std::make_unique<KiwiSDRClient>();
            client->init(url);
            client->onSamples = [buffer = audio, connection = client.get()](const dsp::complex_t* data, int count) {
                buffer->push(data, count, connection->audioRate());
            };
            client->start();
            started = true;
            startTime = Clock::now();
            applyTimeLimit();
        }

        void applyTimeLimit() {
            if (started) { timeLimit.start(startTime + std::chrono::seconds(mod->receiveDuration)); }
        }

        std::vector<float> peaks;

        void stop() {
            retireClient();
            if (wf) {
                peaks = std::move(wf->peaks);
                if (peaks.size() > 10) {
                    peaks.erase(peaks.begin(), peaks.begin() + 10); // Discard startup noise.
                }
                wf.reset();
            }
        }

        void retireClient() {
            started = false;
            timeLimit.stop();
            lastTunedFrequency.reset();
            audio.reset();
            if (client) { receiverRetirement().retire(std::move(client)); }
        }

        void tick(double frequency) {
            if (!client) { return; }
            if (!client->running.load()) {
                stop();
                return;
            }
            // Connection readiness is already a synchronized latest value.
            // Use the owner's existing retune path for the first tune too.
            if (!client->connected.load()) {
                lastTunedFrequency.reset();
                return;
            }
            if (lastTunedFrequency == frequency) { return; }
            client->tune(frequency, KiwiSDRClient::TUNE_REAL);
            lastTunedFrequency = frequency;
        }

        void pumpAudio() {
            std::array<dsp::stereo_t, ReceiverAudio::Capacity> samples;
            int sampleRate = 0;
            const int count = audio->tryRead(samples.data(), static_cast<int>(samples.size()), sampleRate);
            if (count == 0) { return; }
            if (!wf) {
                wf = std::make_unique<SubWaterfall>(sampleRate, 6000, id);
                wf->setFreqVisible(false);
                wf->init();
            }
            wf->addAudioSamples(samples.data(), count, sampleRate);
        }

        void DrawChart(const std::vector<float> &values, int width, int height) {
            if (values.empty()) {
                return;
            }

            // Calculate min and max values
            float minValue = *std::min_element(values.begin(), values.end());
            float maxValue = *std::max_element(values.begin(), values.end());
            if (maxValue - minValue < 10 ) {
                minValue = minValue - 10;
                maxValue = maxValue + 10;
            }

            // Set the next window size and disable resizing
            ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Always);
            if (ImGui::BeginChild(("websdr_peakchart_" + id).c_str(), ImVec2(0, 0), false, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoTitleBar)) {
                ImDrawList *draw_list = ImGui::GetWindowDrawList();

                // Calculate scale factors to map the values to the drawable area
                float scaleX = float(width) / (values.size() - 1);
                float scaleY = float(height) / (maxValue - minValue);

                ImVec2 origin = ImGui::GetCursorScreenPos(); // top-left of the drawable area

                // Draw lines or points
                if (values.size() < width) {
                    // Draw lines if there are fewer values than the drawable width
                    for (size_t i = 1; i < values.size(); i++) {
                        draw_list->AddLine(
                                ImVec2(origin.x + (i - 1) * scaleX, origin.y + (maxValue - values[i - 1]) * scaleY),
                                ImVec2(origin.x + i * scaleX, origin.y + (maxValue - values[i]) * scaleY),
                                IM_COL32(255, 255, 255, 255));
                    }
                } else {
                    // Draw points if there are more or equal values than the drawable width
                    for (size_t i = 0; i < values.size(); i++) {
                        draw_list->AddCircleFilled(
                                ImVec2(origin.x + i * scaleX, origin.y + (maxValue - values[i]) * scaleY),
                                2.0f, IM_COL32(255, 255, 255, 255));
                    }
                }

                // Calculate the step size for the grid lines based on the font size
                float stepY = ImGui::GetTextLineHeight();
                int numGridLines = int(height / stepY);
                float valueStepY = (maxValue - minValue) / numGridLines;
                for (int i = 0; i <= numGridLines; ++i) {
                    float valueY = minValue + i * valueStepY;

                    // Convert value to screen coordinates
                    float screenY = origin.y + (maxValue - valueY) * scaleY;

                    // Draw label
                    ImGui::SetCursorScreenPos(ImVec2(origin.x, screenY));
                    ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "%.2f", valueY);

                    // Draw grid line
                    draw_list->AddLine(
                            ImVec2(origin.x, screenY),
                            ImVec2(origin.x + width, screenY),
                            IM_COL32(128, 128, 128, 128));
                }

                // Find maximum value and add circles
                auto maxElemIt = std::max_element(values.begin(), values.end());
                if (maxElemIt != values.end()) {
                    float posX = scaleX * std::distance(values.begin(), maxElemIt);
                    float posY = 0;

                    // Draw circle
                    draw_list->AddCircleFilled(ImVec2(origin.x + posX, origin.y + posY), 5, IM_COL32(0, 255, 0, 255));

                    //                    // Draw text
                    //                    ImGui::SetCursorScreenPos(ImVec2(origin.x + posX, origin.y + ImGui::GetTextLineHeight()));
                    //                    ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "%.2f", maxValue);
                }
            }
            ImGui::EndChild();
        }

        void draw() {
            if (!started) {
//                ImGui::TextUnformatted(loc.c_str());
                if (peaks.empty()) {
                    ImGui::TextUnformatted(("KiwiSDR: " + url).c_str());
                    ImGui::TextUnformatted("Auto STOP in 15 sec");
                }
                if (ImGui::Button("Start all")) {
                    for (auto &r: mod->receivers) {
                        r->start();
                    }
                }
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                if (!peaks.empty()) {
                    ImGui::SameLine();
                    float maxValue = *std::max_element(peaks.begin(), peaks.end());
                    float minValue = *std::min_element(peaks.begin(), peaks.end());
                    ImGui::Text("SNR: %.2f dB", maxValue - minValue);
                    DrawChart(peaks, avail.x, avail.y);
                }
            } else {
                if (ImGui::BeginChild(("child_" + id).c_str(), ImVec2(0, 0), false,
                                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollWithMouse |
                                      ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove)) {
                    if (wf) { wf->draw(); }
                    else { ImGui::TextUnformatted("Waiting for audio"); }
                }
                ImGui::EndChild();
            }
        }
    };

    ReportsMonitorModule(std::string name, std::string root) : selector(&config, "WebSDR View", "KiwiSDR receivers") {
        this->name = name;
        (void)root;
        selector.setPickAction("Add", [this](const remote::RemoteEntry& entry) { addReceiver(entry.target.hostPort(), entry.location); });
        gui::menu.registerEntry(name, _menuHandler, this, NULL);
        frameDrawHandler.ctx = this;
        frameDrawHandler.handler = _frameDrawHandler;
        gui::mainWindow.onFrameDraw.bindHandler(&frameDrawHandler);
        gui::onAppSuspended().bindHandler(&suspendHandler);
    }

    ~ReportsMonitorModule() {
        gui::onAppSuspended().unbindHandler(&suspendHandler);
        gui::mainWindow.onFrameDraw.unbindHandler(&frameDrawHandler);
        gui::menu.removeEntry(name);
        for (auto &receiver: receivers) {
            receiver->stop();
        }
    }

    void postInit() {
        json stored;
        {
            auto configAccess = config.read();
            configAccess.tryGet("duration", receiveDuration);
            configAccess.tryGet("visible", visible);
            stored = configAccess.value("receivers", json::object());
        }
        if (stored.is_object()) {
            for (auto [k, c]: stored.items()) {
                if (!c.is_object() || !c.contains("url") || !c.contains("loc") || !c["url"].is_string() || !c["loc"].is_string()) {
                    continue;
                }
                std::string url = c["url"];
                std::string loc = c["loc"];
                const std::shared_ptr<SingleReceiver> &recvr = std::make_shared<SingleReceiver>(k, url, loc, this);
                receivers.emplace_back(recvr);
            }
        }
    }

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
        for (auto& receiver : receivers) { receiver->stop(); }
    }

    void retireClients() {
        for (auto& receiver : receivers) { receiver->retireClient(); }
    }

    bool isEnabled() {
        return enabled;
    }


    std::vector<std::shared_ptr<SingleReceiver>> receivers;
    int receiveDuration = 15;
    bool visible = true;

private:
    void addReceiver(const std::string& hostPort, const std::string& loc) {
        if (std::find_if(receivers.begin(), receivers.end(), [&](const std::shared_ptr<SingleReceiver> &r) {
            return r->url == hostPort;
        }) != receivers.end()) { return; }
        using namespace std::chrono;
        auto epochMs = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        auto recvr = std::make_shared<SingleReceiver>(std::to_string(epochMs), hostPort, loc, this);
        receivers.push_back(recvr);
        auto configAccess = config.edit();
        ConfigManager::EditSection entry = configAccess.section("receivers", recvr->id);
        entry.set("url", recvr->url);
        entry.set("loc", recvr->loc);
    }

    void menuHandler() {
        auto removeIndex = -1;
        ImGui::LeftLabel("Seconds to receive:");
        ImGui::FillWidth();
        if (ImGui::SliderInt("##_websdr_duration_", &receiveDuration, 15, 45)) {
            config.edit().set("duration", receiveDuration);
            for (auto& receiver : receivers) { receiver->applyTimeLimit(); }
        }
        ImGui::LeftLabel("Enabled");
        if (ImGui::Checkbox("##_websdr_visible_", &visible)) {
            config.edit().set("visible", visible);
        }
        if (ImGui::Button("Add new...")) {
            selector.open(remote::RemoteKind::KiwiSDR);
        }
        for (int ri=0; ri< receivers.size(); ri++) {
            std::shared_ptr<SingleReceiver> recvr = receivers[ri];
            ImGui::BeginDisabled(recvr->started);
            // Receiver locations are arbitrary-length strings; keep the button
            // inside the menu column and let the label clip instead.
            if (ImGui::ActionButton(("delete: "+recvr->loc).c_str())) {
                removeIndex = ri;
            }
            ImGui::EndDisabled();
        }
        if (removeIndex != -1) {
            std::shared_ptr<SingleReceiver> recvr = receivers[removeIndex];
            config.edit().section("receivers").erase(recvr->id);
            receivers.erase(receivers.begin() + removeIndex);
        }
        selector.draw();
    }

    void drawReceiverWindows() {
        if (!enabled) { return; }
        const double frequency = gui::freqSelect.frequency;
        for (auto& receiver : receivers) {
            if (receiver->started) { receiver->pumpAudio(); }
            receiver->tick(frequency);
        }
        if (!visible || receivers.empty()) { return; }

        int index = 0;
        for (auto &receiver: receivers) {
            std::string title = receiver->loc.empty() ? receiver->url : receiver->loc;
            ImVec2 defaultSize(style::dp(320.0f), style::dp(220.0f));
            ImVec2 defaultPos(style::dp(16.0f) + (index % 3) * style::dp(340.0f),
                              std::max(style::dp(64.0f), ImGui::GetIO().DisplaySize.y - style::dp(260.0f) - (index / 3) * style::dp(240.0f)));
            ImGui::SetNextWindowPos(defaultPos, ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(defaultSize, ImGuiCond_FirstUseEver);
            if (ImGui::Begin(("WebSDR: " + title + "##websdr_view_" + receiver->id).c_str())) {
                receiver->draw();
            }
            ImGui::End();
            index++;
        }
    }

    static void _menuHandler(void *ctx) {
        ((ReportsMonitorModule *) ctx)->menuHandler();
    }

    static void _frameDrawHandler(MainWindow::FrameDrawArgs, void *ctx) {
        ((ReportsMonitorModule *) ctx)->drawReceiverWindows();
    }

    std::string name;
    bool enabled = true;
    EventHandler<MainWindow::FrameDrawArgs> frameDrawHandler;
    // Nobody watches a suspended app: free the receivers' slots at once.
    EventHandler<bool> suspendHandler{
        [](bool suspended, void* ctx) {
            if (!suspended) { return; }
            for (auto& receiver : static_cast<ReportsMonitorModule*>(ctx)->receivers) { receiver->stop(); }
        }, this
    };
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/websdr_view.json");
    config.load(json::object());
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance *_CREATE_INSTANCE_(std::string name) {
    return new ReportsMonitorModule(name, core::args["root"].s());
}

MOD_EXPORT void _DELETE_INSTANCE_(void *instance) {
    delete (ReportsMonitorModule *) instance;
}

MOD_EXPORT void _END_() {
    for (auto& [name, entry] : core::moduleManager.instances) {
        if (entry.module.info == &_INFO_) {
            static_cast<ReportsMonitorModule*>(entry.instance)->retireClients();
        }
    }
    // Rendering has stopped. Join before the core releases libcurl.
    receiverRetirement().finish();
    config.shutdown();
}
