#include <gui/widgets/waterfall_history.h>
#include <cstdlib>
#include <iostream>

namespace {
    void require(bool condition, const char* message) {
        if (condition) { return; }
        std::cerr << message << '\n';
        std::exit(1);
    }

    void append(ImGui::WaterfallHistory& history, float value) {
        float* row = history.append(4);
        require(row, "Could not allocate a row");
        std::fill_n(row, 4, value);
    }
}

int main() {
    ImGui::WaterfallHistory history;
    require(history.size() == 0 && !history.latest(), "New history must be empty");
    history.resize(4);
    for (int i = 1; i <= 5; ++i) { append(history, float(i)); }
    require(history.size() == 4 && history.slot(0) != 0, "Test must wrap with a nonzero newest slot");
    const float* newest = history.latest();
    const float* second = history.row(1);
    const int slot = history.slot(0);

    history.resize(4);
    require(history.slot(0) == slot && history.size() == 4 && history.latest() == newest,
            "Same height must preserve every raw row and the ring position");
    history.resize(2);
    require(history.size() == 2 && history.latest() == newest && history.row(1) == second,
            "Shrink must retain the newest rows in order without copying bins");
    require(history.latest()[3] == 5 && history.row(1)[3] == 4, "Shrink must preserve the data");
    history.resize(5);
    require(history.size() == 2 && history.latest() == newest && history.row(1) == second,
            "Grow must retain the same rows without inventing history");
    append(history, 6);
    require(history.size() == 3 && history.latest()[3] == 6 && history.row(1) == newest,
            "A push after resizing must prepend to the retained history");

    history.clear();
    require(history.size() == 0 && !history.latest(), "Clear must hide all previous rows");
    auto* hidden = history.overwriteNewest(4);
    require(hidden && history.overwriteNewest(4) == hidden && history.size() == 1,
            "Hidden writes must reuse a single live row");
    history.releaseRows();
    auto* wider = history.append(16);
    require(wider && history.size() == 1, "A new FFT size must start a fresh history");
    std::fill_n(wider, 16, -100.0f);
    require(history.latest()[15] == -100.0f, "The new row must have room for every bin");
}
