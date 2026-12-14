#pragma once
#include <imgui.h>

#define IS_IN_AREA(pos, min, max)   (pos.x >= min.x && pos.x < max.x && pos.y >= min.y && pos.y < max.y)

namespace ImGui {
    inline bool IsPhysicalCtrlDown() {
        const auto& io = GetIO();
        // ImGui maps physical Control to Super when macOS input behavior is enabled.
        return io.ConfigMacOSXBehaviors ? io.KeySuper : io.KeyCtrl;
    }
}
