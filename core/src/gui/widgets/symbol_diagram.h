#pragma once

#include <imgui.h>
#include <imgui_internal.h>
#include <dsp/stream.h>
#include <vector>
#include <mutex>

namespace ImGui {
    class SymbolDiagram {
    public:
        SymbolDiagram(float _scale = 1.0f, int count = 1024);
        ~SymbolDiagram();

        void draw(const ImVec2& size_arg = ImVec2(0, 0));

        float* acquireBuffer();

        void releaseBuffer();

        // Copies up to sampleCount values when the handoff is available.
        // DSP can call this inline (see dsp::buffer::FrameTap).
        void tryWrite(const float* data, int count);

        // The owner calls this with the producer stopped.
        void clear();

        std::vector<float> lines;

    private:
        std::mutex bufferMtx;
        std::vector<float> pending;
        std::vector<float> displayed;
        bool updated = false;
        float _scale;
        int sampleCount = 0;
    };
}
