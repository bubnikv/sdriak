#include <imutils.h>
#include <cstdio>

static bool checkModifiers(bool macBehavior, bool control, bool super) {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.ConfigMacOSXBehaviors = macBehavior;
    io.IniFilename = nullptr;
    io.DisplaySize = {640, 480};
    io.Fonts->Build();
    io.AddKeyEvent(ImGuiMod_Ctrl, control);
    io.AddKeyEvent(ImGuiMod_Super, super);
    ImGui::NewFrame();
    const bool physicalControlMatches = ImGui::IsPhysicalCtrlDown() == control;
    const bool clipboardModifierMatches = io.KeyCtrl == (macBehavior ? super : control);
    ImGui::EndFrame();
    ImGui::DestroyContext();

    if (!physicalControlMatches || !clipboardModifierMatches) {
        std::fprintf(stderr, "Wrong modifier state (mac=%d, Control=%d, Super=%d)\n",
                     macBehavior, control, super);
        return false;
    }
    return true;
}

int main() {
    for (int keys = 0; keys < 4; ++keys) {
        const bool control = (keys & 1) != 0;
        const bool super = (keys & 2) != 0;
        if (!checkModifiers(false, control, super) || !checkModifiers(true, control, super)) {
            return 1;
        }
    }
    std::puts("Physical Control and clipboard modifier checks passed in both ImGui input modes.");
}
