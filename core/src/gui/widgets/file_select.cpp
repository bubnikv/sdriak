#include <gui/widgets/file_select.h>

#include <utility>

FileSelect::FileSelect(std::string defaultPath, std::vector<std::string> filters)
    : PathPicker(Kind::File, std::move(defaultPath), std::move(filters)) {}
