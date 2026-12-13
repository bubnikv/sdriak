#include <gui/widgets/image.h>
#include <gui/texture_retirement.h>

namespace ImGui {
    ImageDisplay::ImageDisplay(int width, int height) {
        _width = width;
        _height = height;
        for (auto& pixels : storage) { pixels.resize(size_t(width) * height); }
        buffer = storage[0].data();
        readyBuffer = storage[1].data();
        activeBuffer = storage[2].data();
    }

    ImageDisplay::~ImageDisplay() {
        gui::retireTexture(textureId);
    }

    void ImageDisplay::draw(const ImVec2& size_arg) {
        ImGuiWindow* window = GetCurrentWindow();
        ImGuiStyle& style = GetStyle();
        ImVec2 min = window->DC.CursorPos;

        // Calculate scale
        float width = CalcItemWidth();
        float height = roundf((width / (float)_width) * (float)_height);

        ImVec2 size = CalcItemSize(size_arg, CalcItemWidth(), height);
        ImRect bb(min, ImVec2(min.x + size.x, min.y + size.y));

        ItemSize(size, style.FramePadding.y);
        if (!ItemAdd(bb, 0)) {
            return;
        }

        bool changed = false;
        {
            std::unique_lock lock(bufferMtx, std::try_to_lock);
            if (lock && newData) {
                std::swap(readyBuffer, activeBuffer);
                newData = false;
                changed = true;
            }
        }
        if (changed || !textureId) { updateTexture(); }

        window->DrawList->AddImage((ImTextureID)(intptr_t)textureId, min, ImVec2(min.x + width, min.y + height));
    }

    void ImageDisplay::swap() {
        {
            std::lock_guard lock(bufferMtx);
            std::swap(buffer, readyBuffer);
            newData = true;
        }
        memset(buffer, 0, size_t(_width) * _height * sizeof(uint32_t));
    }

    void ImageDisplay::updateTexture() {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (!textureId) {
            glGenTextures(1, &textureId);
            glBindTexture(GL_TEXTURE_2D, textureId);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, _width, _height, 0, GL_RGBA, GL_UNSIGNED_BYTE, activeBuffer);
        } else {
            glBindTexture(GL_TEXTURE_2D, textureId);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, _width, _height, GL_RGBA, GL_UNSIGNED_BYTE, activeBuffer);
        }
    }

}
