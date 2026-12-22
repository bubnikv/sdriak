#include "gui/smgui.h"
#include <cstdio>

void checkEndpoint(int wireFlag) {
    SmGui::DrawList transmitted;
    transmitted.pushStep(SmGui::DRAW_STEP_INPUT_TEXT, true);
    transmitted.pushString("Host");
    transmitted.pushString("localhost");
    transmitted.pushInt(64);
    transmitted.pushInt(wireFlag);
    unsigned char wire[256]{};
    const int size = transmitted.store(wire, sizeof wire);
    SmGui::DrawList received;
    if (size <= 0 || received.load(wire, size) != size) { std::exit(1); }

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(640, 480);
    io.IniFilename = nullptr;
    io.Fonts->Build();
    ImVec2 inputPos;
    bool typed = false;
    bool entered = false;
    for (int frame = 0; frame < 5; ++frame) {
        if (frame == 1) {
            io.AddMousePosEvent(inputPos.x, inputPos.y);
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        }
        if (frame == 2) { io.AddMouseButtonEvent(ImGuiMouseButton_Left, false); }
        if (frame == 3) { io.AddInputCharacter('x'); }
        if (frame == 4) { io.AddKeyEvent(ImGuiKey_Enter, true); }
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(480, 320));
        ImGui::Begin("Endpoint");
        std::string diffId;
        SmGui::DrawListElem diff{};
        bool syncRequired = false;
        received.draw(diffId, diff, syncRequired);
        if (frame == 0) { inputPos = ImGui::GetItemRectMin(); inputPos.x += 8; inputPos.y += 8; }
        if (frame == 3) { typed = !diffId.empty(); }
        if (frame == 4) { entered = !diffId.empty(); }
        ImGui::End();
        ImGui::EndFrame();
    }
    std::printf("SmGui wire flag %d: emitted while typing=%d, emitted on Enter=%d\n",
                wireFlag, typed, entered);
    ImGui::DestroyContext();
}

int main() {
    checkEndpoint(32);
    checkEndpoint(64);
}
