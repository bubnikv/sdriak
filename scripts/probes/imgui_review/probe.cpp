#include "imgui.h"
#include <cmath>
#include <cstddef>
#include <cstdio>

ImGuiIO& startContext() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(640, 480);
    io.IniFilename = nullptr;
    io.Fonts->Build();
    return io;
}

void checkMacModifier() {
    ImGuiIO& io = startContext();
    io.ConfigMacOSXBehaviors = true;
#if IMGUI_VERSION_NUM < 18900
    io.AddKeyEvent(ImGuiKey_ModCtrl, true);
#else
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
#endif
    ImGui::NewFrame();
    std::printf("macOS physical Control: KeyCtrl=%d KeySuper=%d\n", io.KeyCtrl, io.KeySuper);
    ImGui::EndFrame();
    ImGui::DestroyContext();
}

void checkEndpoint(int wireFlag) {
    ImGuiIO& io = startContext();
    char value[64] = "localhost";
    ImVec2 inputPos;
    bool typed = false;
    bool entered = false;
    for (int frame = 0; frame < 5; ++frame) {
        if (frame == 1) {
            io.AddMousePosEvent(inputPos.x, inputPos.y);
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        }
        if (frame == 2) {
            io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        }
        if (frame == 3) { io.AddInputCharacter('x'); }
        if (frame == 4) { io.AddKeyEvent(ImGuiKey_Enter, true); }
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(480, 320));
        ImGui::Begin("Endpoint");
        bool changed = ImGui::InputText("Host", value, sizeof value, wireFlag);
        if (frame == 0) { inputPos = ImGui::GetItemRectMin(); inputPos.x += 8; inputPos.y += 8; }
        if (frame == 3) { typed = changed; }
        if (frame == 4) { entered = changed; }
        ImGui::End();
        ImGui::EndFrame();
    }
    std::printf("endpoint wire flag %d: changed when typing=%d, changed on Enter=%d\n",
                wireFlag, typed, entered);
    ImGui::DestroyContext();
}

void checkFontAtlas(const char* fontPath, float scale, bool android) {
    ImGuiIO& io = startContext();
    io.Fonts->Clear();
    if (android) { io.Fonts->Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight; }
    ImFontGlyphRangesBuilder baseBuilder;
    baseBuilder.AddRanges(io.Fonts->GetGlyphRangesDefault());
    baseBuilder.AddRanges(io.Fonts->GetGlyphRangesCyrillic());
    const ImWchar latinExtA[] = { 0x0100, 0x017F, 0 };
    baseBuilder.AddRanges(latinExtA);
    baseBuilder.AddChar(0x03B1);
    baseBuilder.AddChar(0x03C0);
    baseBuilder.AddChar(0x2015);
    baseBuilder.AddChar(0x2030);
    baseBuilder.AddChar(0x20AC);
    ImVector<ImWchar> baseRanges;
    baseBuilder.BuildRanges(&baseRanges);
    ImFontGlyphRangesBuilder hugeBuilder;
    hugeBuilder.AddText("SDRIAK");
    ImVector<ImWchar> hugeRanges;
    hugeBuilder.BuildRanges(&hugeRanges);
    const ImWchar labelRange[] = { 0x0020, 0x007E, 0 };
    const ImWchar bigRange[] = { '.', '9', 0 };
    ImFontConfig labelConfig;
    labelConfig.OversampleH = 2;
    io.Fonts->AddFontFromFileTTF(fontPath, std::round(16.0f * scale), nullptr, baseRanges.Data);
    io.Fonts->AddFontFromFileTTF(fontPath, std::round(22.0f * scale), &labelConfig, labelRange);
    io.Fonts->AddFontFromFileTTF(fontPath, std::round(45.0f * scale), nullptr, bigRange);
    io.Fonts->AddFontFromFileTTF(fontPath, std::round(128.0f * scale), nullptr, hugeRanges.Data);
    io.Fonts->Build();
    std::printf("font atlas scale %.1f, %s packing: %d x %d\n", scale,
                android ? "Android" : "desktop", io.Fonts->TexWidth, io.Fonts->TexHeight);
    ImGui::DestroyContext();
}

void checkNumeric() {
    startContext();
    ImGui::NewFrame();
    ImGui::Begin("Numeric endpoint");
    int port = 1234;
    ImGui::InputInt("Port", &port, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::End();
    ImGui::EndFrame();
    ImGui::DestroyContext();
    std::puts("numeric field frame rendered");
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && argv[1][0] == '-') {
        if (argv[1][1] == 'n') { checkNumeric(); }
        else { checkEndpoint(64); }
        return 0;
    }
    std::printf("ImGui %s, ImGuiIO size=%zu, KeyCtrl offset=%zu, ImGuiStyle size=%zu\n",
                IMGUI_VERSION, sizeof(ImGuiIO), offsetof(ImGuiIO, KeyCtrl), sizeof(ImGuiStyle));
    checkMacModifier();
    checkEndpoint(32);
    if (IMGUI_VERSION_NUM >= 19100) { checkEndpoint(64); }
    if (argc > 1) {
        checkFontAtlas(argv[1], 1, false);
        checkFontAtlas(argv[1], 2, false);
        checkFontAtlas(argv[1], 3, true);
    }
}

