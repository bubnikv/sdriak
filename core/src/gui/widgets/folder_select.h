#pragma once

#include <gui/widgets/path_picker.h>

class FolderSelect : public gui::PathPicker {
public:
    FolderSelect(std::string defaultPath);
};
