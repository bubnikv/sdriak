#pragma once

#include <imgui.h>
#include <imgui_internal.h>
#include <dsp/stream.h>
#include <array>
#include <vector>
#include <mutex>

#include <utils/opengl_include_code.h>

namespace ImGui {
    class ImageDisplay {
    public:
        ImageDisplay(int width, int height);
        ~ImageDisplay();
        void draw(const ImVec2& size_arg = ImVec2(0, 0));
        void swap();

        void* buffer;

    private:
        void updateTexture();

        std::mutex bufferMtx;
        std::array<std::vector<uint32_t>, 3> storage;
        void* readyBuffer;
        void* activeBuffer;

        int _width;
        int _height;

        GLuint textureId = 0;

        bool newData = false;
    };
}
