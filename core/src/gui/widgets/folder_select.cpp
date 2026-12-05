#include <gui/widgets/folder_select.h>

#include <utility>

FolderSelect::FolderSelect(std::string defaultPath)
    : PathPicker(Kind::Folder, std::move(defaultPath)) {}
