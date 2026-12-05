#pragma once

#include <utils/opengl_include_code.h>
#include <vector>

namespace gui {
    // Texture IDs used by ImGui draw commands stay valid through submission
    // of that frame. The UI thread calls these with its context current.
    void retireTexture(GLuint texture);
    void retireTextures(std::vector<GLuint> textures);
    void deleteRetiredTextures();
}
