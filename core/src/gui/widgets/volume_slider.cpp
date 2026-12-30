#include <gui/widgets/volume_slider.h>

#include <gui/icons.h>
#include <gui/style.h>
#include <signal_path/signal_path.h>

#include <algorithm>

namespace ImGui {
    void VolumeSlider(const std::string& name, const std::string& prefix, float width, float btnHeight, int btnBorder, bool sameLine) {
        float height = ImGui::GetTextLineHeightWithSpacing() + 2;
        if (btnHeight > 0) {
            height = btnHeight;
        }
        // The mute button is drawn as a `height`-sized glyph inside `btnBorder`
        // padding, so it occupies more than `height`. Budgeting with `height` alone
        // made the group overrun its requested width by 2 * btnBorder, shifting
        // everything after it in the top bar.
        float btnFootprint = height + 2.0f * (float)btnBorder;
        // The slider's own height, not a stand-in: GetTextLineHeightWithSpacing()+2
        // happens to equal it under the desktop style (ItemSpacing.y 4 + 2 ==
        // 2 * FramePadding.y 3) but is 13 px short under the touch style, which
        // pushed the slider off the button's centre line on Android. Centre it in
        // whichever of the two is taller -- in the menu (no button border) the
        // slider is the taller one, and it must not be pulled above the row.
        float sliderHeight = ImGui::GetFrameHeight();
        float sliderYOfs   = std::max(btnFootprint - sliderHeight, 0.0f) / 2.0f;

        float ypos = ImGui::GetCursorPosY();
        float sliderOffset = ImGui::GetStyle().ItemSpacing.x; // SameLine() gap between button and slider
        float minSliderWidth = style::dp(80.0f);
        width = std::max(width, btnFootprint + sliderOffset + minSliderWidth);

        const auto& streams = sigpath::sinkManager.getStreams();
        const auto it = streams.find(name);
        if (it == streams.end() || name == "") {
            float dummy = 0.0f;
            style::beginDisabled();
            ImGui::PushID(ImGui::GetID(("sdrpp_unmute_btn_" + name).c_str()));
            ImGui::ImageButtonPadded("##btn", icons::MUTED, ImVec2(height, height), btnBorder, ImVec4(0, 0, 0, 0), ImGui::GetStyleColorVec4(ImGuiCol_Text));
            ImGui::PopID();
            ImGui::SameLine();
            ImGui::SetNextItemWidth(std::max(width - btnFootprint - sliderOffset, minSliderWidth));
            ImGui::SetCursorPosY(ypos + sliderYOfs);
            ImGui::SliderFloat((prefix + name).c_str(), &dummy, 0.0f, 1.0f, "");
            style::endDisabled();
            if (sameLine) { ImGui::SetCursorPosY(ypos); }
            return;
        }

        SinkManager::Stream* stream = it->second;

        if (stream->getMuted()) {
            ImGui::PushID(ImGui::GetID(("sdrpp_unmute_btn_" + name).c_str()));
            if (ImGui::ImageButtonPadded("##btn", icons::MUTED, ImVec2(height, height), btnBorder, ImVec4(0, 0, 0, 0), ImGui::GetStyleColorVec4(ImGuiCol_Text))) {
                stream->setMuted(false);
                sigpath::sinkManager.saveStreamConfig(name);
            }
            ImGui::PopID();
        }
        else {
            ImGui::PushID(ImGui::GetID(("sdrpp_mute_btn_" + name).c_str()));
            if (ImGui::ImageButtonPadded("##btn", icons::UNMUTED, ImVec2(height, height), btnBorder, ImVec4(0, 0, 0, 0), ImGui::GetStyleColorVec4(ImGuiCol_Text))) {
                stream->setMuted(true);
                sigpath::sinkManager.saveStreamConfig(name);
            }
            ImGui::PopID();
        }

        ImGui::SameLine();

        ImGui::SetNextItemWidth(std::max(width - btnFootprint - sliderOffset, minSliderWidth));
        ImGui::SetCursorPosY(ypos + sliderYOfs);
        float volume = stream->getVolume();
        if (ImGui::SliderFloat((prefix + name).c_str(), &volume, 0.0f, 1.0f, "")) {
            stream->setVolume(volume);
            sigpath::sinkManager.saveStreamConfig(name);
        }
        if (sameLine) { ImGui::SetCursorPosY(ypos); }
    }
}
