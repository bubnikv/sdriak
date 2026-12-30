#pragma once
#include <imgui/imgui.h>

#include <string>

namespace ImGui {
    // Mute button and volume of the audio stream `name` in
    // sigpath::sinkManager, disabled if there is no such stream. Stores what
    // the user changes. btnHeight <= 0 takes the height of a text line;
    // sameLine leaves the cursor at the top of the row.
    void VolumeSlider(const std::string& name, const std::string& prefix, float width, float btnHeight = -1.0f, int btnBorder = 0, bool sameLine = false);
}
