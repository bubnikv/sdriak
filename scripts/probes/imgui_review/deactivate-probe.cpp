#include "imgui.h"
#include <cstdio>

int main() {
    for (int scenario : {0, 1, 2, 3, 4}) {
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.DisplaySize = {640, 480};
        io.Fonts->Build();
        char filename[64] = "old";
        int rate = 1234;
        ImVec2 elsewhere{};
        ImVec2 plus{};
        std::printf("Scenario %d (0 text Escape, 1 text blur, 2 numeric Escape, 3 numeric blur, 4 plus)\n", scenario);
        for (int frame = 0; frame < 8; ++frame) {
            if (frame == 3 && scenario != 4) {
                io.AddInputCharactersUTF8(scenario < 2 ? "new" : "2345");
            }
            if (frame == 5 && (scenario == 0 || scenario == 2)) {
                io.AddKeyEvent(ImGuiKey_Escape, true);
            }
            if (frame == 4 && scenario != 0 && scenario != 2) {
                const auto p = scenario == 4 ? plus : elsewhere;
                io.AddMousePosEvent(p.x, p.y);
            }
            if (frame == 5 && scenario != 0 && scenario != 2) {
                io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
            }
            if (frame == 6 && scenario != 0 && scenario != 2) {
                io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
            }
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({0, 0});
            ImGui::SetNextWindowSize({480, 320});
            ImGui::Begin("Fields");
            if (frame == 1 && scenario != 4) { ImGui::SetKeyboardFocusHere(); }
            ImGui::SetNextItemWidth(250.0f);
            const bool changed = scenario < 2
                ? ImGui::InputText("Filename", filename, sizeof(filename), ImGuiInputTextFlags_AutoSelectAll)
                : ImGui::InputInt("Rate", &rate, 1000, 100000);
            const bool active = ImGui::IsItemActive();
            const bool deactivated = ImGui::IsItemDeactivated();
            const bool commit = ImGui::IsItemDeactivatedAfterEdit();
            const ImVec2 field = ImGui::GetItemRectMin();
            const float size = ImGui::GetFrameHeight();
            plus = {field.x + 250 - size / 2, field.y + size / 2};
            ImGui::Button("Elsewhere");
            const auto min = ImGui::GetItemRectMin();
            const auto max = ImGui::GetItemRectMax();
            elsewhere = {(min.x + max.x) / 2, (min.y + max.y) / 2};
            ImGui::End();
            ImGui::Render();
            if (changed || deactivated || frame == 5 || frame == 6) {
                std::printf("frame=%d active=%d changed=%d deactivated=%d commit=%d text=%s number=%d\n",
                            frame, active, changed, deactivated, commit, filename, rate);
            }
        }
        ImGui::DestroyContext();
    }
}
