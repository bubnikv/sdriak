// The Sinks menu and the volume slider on the real SinkManager, without a
// window: what the user selects reaches the stream and is stored.
#include "test_support.h"
#include "frameless_ui.h"

#include <core.h>
#include <gui/menus/sink.h>
#include <gui/widgets/volume_slider.h>

#include <cmath>
#include <string>

namespace {
    using test_support::expect;

    struct FakeSink final : SinkManager::Sink {
        void start() override {}
        void stop() override {}
        void menuHandler() override { drawn++; }
        static inline int drawn = 0;
    };

    json stored(const std::string& stream) {
        return core::configManager.read().section("streams").value(stream, json());
    }

    void drawMenu() { sinkmenu::draw(nullptr); }

    ImGuiWindow& window(const char* name) {
        auto* found = ImGui::FindWindowByName(name);
        expect(found != nullptr, "a window was not drawn");
        return *found;
    }

    void selectSink(SinkManager::Stream& stream) {
        frameless_ui::press("Test", "##_sdrpp_sink_select_Radio", drawMenu);
        frameless_ui::frame(drawMenu);
        const int second = 1;
        const ImGuiID item = ImHashData(&second, sizeof(second), window("##Combo_00").ID);
        ImGui::ActivateItemByID(ImHashStr("Fake", 0, item));
        frameless_ui::frame(drawMenu);
        expect(stream.getProviderName() == "Fake" && dynamic_cast<FakeSink*>(stream.getSink()), "the selected sink is not in use");
        expect(stored("Radio").value("sink", "") == "Fake", "the selected sink is not stored");
        FakeSink::drawn = 0;
        frameless_ui::frame(drawMenu);
        expect(FakeSink::drawn == 1, "the menu does not show the sink's own settings");
    }

    void pressMute(const char* button) {
        const ImGuiID parent = window("Test").ID;
        const ImGuiID outer = ImHashStr(button, 0, parent);
        ImGui::ActivateItemByID(ImHashStr("##btn", 0, ImHashData(&outer, sizeof(outer), parent)));
        frameless_ui::frame(drawMenu);
    }

    void mute(SinkManager::Stream& stream) {
        pressMute("sdrpp_mute_btn_Radio");
        expect(stream.getMuted() && stored("Radio").value("muted", false), "mute did not reach the stream and the configuration");
        pressMute("sdrpp_unmute_btn_Radio");
        expect(!stream.getMuted() && !stored("Radio").value("muted", true), "the stream stayed muted");
    }

    // A click at a quarter and at three quarters of the slider.
    void volume(SinkManager::Stream& stream, const std::string& name) {
        ImRect slider;
        const auto draw = [&] {
            ImGui::SetWindowSize(ImVec2(600, 300)); // the slider is wider than the default
            ImGui::VolumeSlider(name, "##volume_", 400);
            slider = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        };
        const bool exists = name == "Radio";
        frameless_ui::frame(draw);
        auto& io = ImGui::GetIO();
        for (const float part : { 0.25f, 0.75f }) {
            const float before = stream.getVolume();
            io.AddMousePosEvent(slider.Min.x + part * slider.GetWidth(), slider.GetCenter().y);
            frameless_ui::frame(draw);
            io.AddMouseButtonEvent(0, true);
            frameless_ui::frame(draw);
            io.AddMouseButtonEvent(0, false);
            frameless_ui::frame(draw);
            if (!exists) {
                expect(stream.getVolume() == before && stored(name).is_null(), "a slider without a stream changed something");
                continue;
            }
            expect(std::fabs(stream.getVolume() - part) < 0.05f, "the volume does not follow the slider");
            expect(std::fabs(stored("Radio").value("volume", -1.0f) - stream.getVolume()) < 1e-6f, "the volume is not stored");
        }
    }
}

int main() {
    return test_support::run("sink_menu_tests", [] {
        test_support::TemporaryDirectory root("sink_menu_tests_");
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());
        frameless_ui::Context context;

        SinkManager::SinkProvider provider{ [](SinkManager::Stream*, std::string, void*) -> SinkManager::Sink* { return new FakeSink; }, nullptr };
        sigpath::sinkManager.registerSinkProvider("Fake", provider);
        dsp::stream<dsp::stereo_t> audio;
        EventHandler<float> rateChanged{ [](float, void*) {}, nullptr };
        SinkManager::Stream stream(&audio, &rateChanged, 48000);
        sigpath::sinkManager.registerStream("Radio", &stream);
        expect(stream.getProviderName() == "None", "a new stream has an output");

        selectSink(stream);
        mute(stream);
        volume(stream, "Radio");
        volume(stream, "missing");

        // The next start restores it.
        stream.setVolume(0.1f);
        sigpath::sinkManager.setStreamSink("Radio", "None");
        sinkmenu::init();
        expect(stream.getProviderName() == "Fake" && std::fabs(stream.getVolume() - 0.75f) < 0.05f, "the stored settings were not restored");

        sigpath::sinkManager.unregisterSinkProvider("Fake");
        expect(stream.getProviderName() == "None", "a stream kept a sink that is gone");
        sigpath::sinkManager.unregisterStream("Radio");
        core::configManager.shutdown();
    });
}
