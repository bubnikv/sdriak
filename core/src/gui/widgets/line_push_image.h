#pragma once

#include <imgui.h>
#include <imgui_internal.h>
#include <gui/widgets/line_image_rows.h>
#include <string>
#include <vector>

#include <utils/opengl_include_code.h>

namespace ImGui {
    class LinePushImage {
    public:
        LinePushImage(int frameWidth, int reservedIncrement);
        ~LinePushImage();

        void draw(const ImVec2& size_arg = ImVec2(0, 0));

        uint8_t* acquireNextLine(int count = 1);

        void releaseNextLine();

        void clear();

        void save(std::string path);

        int getLineCount();

    private:
        void uploadRows(gui::LineImageRows::Progress source);

        const int frameWidth;
        gui::LineImageRows rows;
        uint32_t generation = 0;
        int uploadedRows = 0;
        int textureRows = 0;
        int lastUploadFrame = -1;
        std::vector<uint8_t> staging;
        std::vector<GLuint> textures;
    };
}
