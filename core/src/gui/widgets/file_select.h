#pragma once

#include <gui/widgets/path_picker.h>

class FileSelect : public gui::PathPicker {
public:
    FileSelect(std::string defaultPath, std::vector<std::string> filters = { "All Files", "*" });
};
