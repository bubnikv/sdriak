#include <gui/widgets/line_push_image.h>
#include <gui/texture_retirement.h>

#include <cmath>

namespace ImGui {
    namespace {
        constexpr int MaxTextureRows = 128;
        constexpr size_t UploadBytes = 512 * 1024;
    }

    LinePushImage::LinePushImage(int frameWidth, int reservedIncrement)
        : frameWidth(frameWidth), rows(frameWidth, reservedIncrement) {}

    LinePushImage::~LinePushImage() {
        gui::retireTextures(std::move(textures));
    }

    void LinePushImage::draw(const ImVec2& size_arg) {
        const auto source = rows.progress();
        if (source.generation != generation) {
            gui::retireTextures(std::move(textures));
            textures.clear();
            generation = source.generation;
            uploadedRows = 0;
        }

        ImGuiWindow* window = GetCurrentWindow();
        if (window->SkipItems || source.rows == 0) { return; }
        const ImVec2 min = window->DC.CursorPos;
        const float width = CalcItemWidth();
        const int layoutRows = std::max(1, uploadedRows);
        const ImVec2 size = CalcItemSize(size_arg, width, std::max(1.0f, std::round(width / frameWidth * layoutRows)));
        ImRect bounds(min, ImVec2(min.x + size.x, min.y + size.y));
        ItemSize(size, GetStyle().FramePadding.y);
        if (!ItemAdd(bounds, 0) || size.y <= 0 || size.x <= 0) { return; }

        if (uploadedRows < source.rows && lastUploadFrame != GetFrameCount()) {
            lastUploadFrame = GetFrameCount();
            uploadRows(source);
        }
        if (uploadedRows == 0) { return; }

        // The layout grows with the uploaded data on subsequent frames.
        // Clip at tile granularity, independent of the size of the capture.
        const double rowHeight = double(size.y) / layoutRows;
        const double tileHeight = rowHeight * textureRows;
        const auto firstTile = static_cast<size_t>(std::clamp(
            std::floor((window->ClipRect.Min.y - min.y) / tileHeight), 0.0, double(textures.size())));
        const auto endTile = static_cast<size_t>(std::clamp(
            std::ceil((std::min(window->ClipRect.Max.y, bounds.Max.y) - min.y) / tileHeight), 0.0,
            double(textures.size())));
        const auto visibleRows = std::min(layoutRows, uploadedRows);
        for (auto tile = firstTile; tile < endTile; ++tile) {
            const int start = static_cast<int>(tile) * textureRows;
            const int count = std::min(textureRows, visibleRows - start);
            if (count <= 0) { break; }
            const float top = min.y + static_cast<float>(rowHeight * start);
            const float bottom = min.y + static_cast<float>(rowHeight * (start + count));
            const ImVec2 uv0(0, 0.5f / textureRows);
            const ImVec2 uv1(1, (count - 0.5f) / textureRows);
            window->DrawList->AddImage((ImTextureID)(intptr_t)textures[tile], ImVec2(min.x, top),
                                       ImVec2(bounds.Max.x, bottom), uv0, uv1);
        }
    }

    uint8_t* LinePushImage::acquireNextLine(int count) {
        return rows.acquire(count);
    }

    void LinePushImage::releaseNextLine() { rows.release(); }

    void LinePushImage::clear() { rows.clear(); }

    void LinePushImage::save(std::string path) {
        // TODO: Implement
    }

    int LinePushImage::getLineCount() { return rows.progress().rows; }

    void LinePushImage::uploadRows(gui::LineImageRows::Progress source) {
        if (!textureRows) {
            GLint limit = 0;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
            if (frameWidth > limit) { textureRows = -1; return; }
            textureRows = std::min(MaxTextureRows, int(limit));
            const size_t batch = std::min(size_t(textureRows), std::max(size_t(1), UploadBytes / rows.rowBytes()));
            staging.resize(batch * rows.rowBytes());
        }
        if (textureRows < 0) { return; }

        const int tileRow = uploadedRows % textureRows;
        const int batch = std::min(textureRows - tileRow, int(staging.size() / rows.rowBytes()));
        const int copied = rows.tryCopy(source, uploadedRows, batch, staging.data());
        if (!copied) { return; }

        if (tileRow == 0) {
            textures.push_back(0);
            glGenTextures(1, &textures.back());
            glBindTexture(GL_TEXTURE_2D, textures.back());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, frameWidth, textureRows, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        } else {
            glBindTexture(GL_TEXTURE_2D, textures.back());
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, tileRow, frameWidth, copied, GL_RGBA, GL_UNSIGNED_BYTE, staging.data());
        uploadedRows += copied;
    }
}
