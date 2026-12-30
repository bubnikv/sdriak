#include <gui/menus/sink.h>
#include <gui/widgets/volume_slider.h>
#include <imgui/imgui.h>
#include <signal_path/signal_path.h>

#include <algorithm>
#include <iterator>
#include <string>

namespace sinkmenu {
    void init() {
        sigpath::sinkManager.loadSinksFromConfig();
    }

    void draw(void* ctx) {
        const float menuWidth = ImGui::GetContentRegionAvail().x;
        const auto& streams = sigpath::sinkManager.getStreams();
        const auto& providers = sigpath::sinkManager.getProviderNames();
        size_t count = 0;

        std::string providersTxt;
        for (const auto& name : providers) {
            providersTxt += name;
            providersTxt += '\0';
        }

        for (const auto& [name, stream] : streams) {
            ImGui::SetCursorPosX((menuWidth / 2.0f) - (ImGui::CalcTextSize(name.c_str()).x / 2.0f));
            ImGui::Text("%s", name.c_str());

            ImGui::SetNextItemWidth(menuWidth);
            int provider = std::distance(providers.begin(), std::find(providers.begin(), providers.end(), stream->getProviderName()));
            if (ImGui::Combo(("##_sdrpp_sink_select_" + name).c_str(), &provider, providersTxt.c_str())) {
                sigpath::sinkManager.setStreamSink(name, providers[provider]);
                sigpath::sinkManager.saveStreamConfig(name);
            }

            stream->getSink()->menuHandler();

            ImGui::VolumeSlider(name, "##_sdrpp_sink_menu_vol_", menuWidth);

            count++;
            if (count < streams.size()) {
                ImGui::Spacing();
                ImGui::Separator();
            }
            ImGui::Spacing();
        }
    }
};
