#include <gui/texture_retirement.h>
#include <imgui_internal.h>

#include <algorithm>
#include <deque>
#include <map>
#include <utility>

namespace gui {
    namespace {
        struct PendingTextures {
            std::deque<std::vector<GLuint>> batches;
            size_t firstTexture = 0;
        };
        std::map<ImGuiContext*, PendingTextures> pending;

        void contextShutdown(ImGuiContext* context, ImGuiContextHook*) {
            // The backend releases the GL context and its remaining objects.
            pending.erase(context);
        }
    }

    void retireTexture(GLuint texture) {
        if (texture) { retireTextures({texture}); }
    }

    void retireTextures(std::vector<GLuint> textures) {
        auto* context = ImGui::GetCurrentContext();
        if (textures.empty() || !context) { return; }
        auto [it, inserted] = pending.try_emplace(context);
        if (inserted) {
            ImGuiContextHook hook;
            hook.Type = ImGuiContextHookType_Shutdown;
            hook.Callback = contextShutdown;
            ImGui::AddContextHook(context, &hook);
        }
        it->second.batches.push_back(std::move(textures));
    }

    void deleteRetiredTextures() {
        const auto it = pending.find(ImGui::GetCurrentContext());
        if (it == pending.end()) { return; }
        auto& [batches, firstTexture] = it->second;
        size_t budget = 32;
        while (budget && !batches.empty()) {
            const auto& batch = batches.front();
            const size_t count = std::min(budget, batch.size() - firstTexture);
            glDeleteTextures(static_cast<GLsizei>(count), batch.data() + firstTexture);
            firstTexture += count;
            budget -= count;
            if (firstTexture == batch.size()) {
                batches.pop_front();
                firstTexture = 0;
            }
        }
    }
}
