#include <gui/widgets/symbol_diagram.h>
#include <algorithm>

namespace ImGui {
    SymbolDiagram::SymbolDiagram(float scale, int count)
        : pending(count), displayed(count), _scale(scale), sampleCount(count) {}

    SymbolDiagram::~SymbolDiagram() = default;

    void SymbolDiagram::draw(const ImVec2& size_arg) {
        ImGuiWindow* window = GetCurrentWindow();
        ImGuiStyle& style = GetStyle();
        ImVec2 min = window->DC.CursorPos;
        ImVec2 size = CalcItemSize(size_arg, CalcItemWidth(), 100);
        ImRect bb(min, ImVec2(min.x + size.x, min.y + size.y));

        ItemSize(size, style.FramePadding.y);
        if (!ItemAdd(bb, 0)) {
            return;
        }

        {
            std::unique_lock lock(bufferMtx, std::try_to_lock);
            if (lock && updated) {
                std::copy(pending.begin(), pending.end(), displayed.begin());
                updated = false;
            }
        }

        window->DrawList->AddRectFilled(min, ImVec2(min.x + size.x, min.y + size.y), IM_COL32(0, 0, 0, 255));
        ImU32 col = ImGui::GetColorU32(ImGuiCol_CheckMark, 0.7f);
        float increment = size.x / (float)sampleCount;
        float val;

        for (auto l : lines) {
            window->DrawList->AddLine(ImVec2(min.x, (((l * _scale) + 1) * (size.y * 0.5f)) + min.y), ImVec2(min.x + size.x, (((l * _scale) + 1) * (size.y * 0.5f)) + min.y), IM_COL32(80, 80, 80, 255));
        }

        for (int i = 0; i < sampleCount; i++) {
            val = displayed[i] * _scale;
            if (val > 1.0f || val < -1.0f) { continue; }
            window->DrawList->AddCircleFilled(ImVec2(((float)i * increment) + min.x, ((val + 1) * (size.y * 0.5f)) + min.y), 2, col);
        }
    }

    float* SymbolDiagram::acquireBuffer() {
        bufferMtx.lock();
        return pending.data();
    }

    void SymbolDiagram::releaseBuffer() {
        updated = true;
        bufferMtx.unlock();
    }

    void SymbolDiagram::tryWrite(const float* data, int count) {
        if (count <= 0) { return; }
        std::unique_lock<std::mutex> lck(bufferMtx, std::try_to_lock);
        if (!lck.owns_lock()) { return; }
        std::copy_n(data, std::min(count, sampleCount), pending.begin());
        updated = true;
    }

    void SymbolDiagram::clear() {
        std::lock_guard lock(bufferMtx);
        std::fill(pending.begin(), pending.end(), 0.0f);
        std::fill(displayed.begin(), displayed.end(), 0.0f);
        updated = false;
    }

}
