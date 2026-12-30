// Which color a bookmark's label has, and what its tooltip says.
#include "bookmark_labels.h"
#include <radio_interface.h>
#include <cstdio>
#include <stdexcept>

namespace {
    void expect(bool condition, const char* message) {
        if (!condition) { throw std::runtime_error(message); }
    }

    WaterfallBookmark bookmark(const char* name, double frequency) {
        WaterfallBookmark wbm{ "Stations", name, IM_COL32(255, 255, 0, 255), {} };
        wbm.bookmark.frequency = frequency;
        wbm.bookmark.mode = RADIO_IFACE_MODE_AM;
        for (bool& day : wbm.bookmark.days) { day = true; }
        return wbm;
    }

    void labels() {
        auto evening = bookmark("Evening", 6000000);
        evening.bookmark.startTime = 1800;
        evening.bookmark.endTime = 2000;
        const std::vector<WaterfallBookmark> all{ bookmark("Always", 5000000), evening };
        const ImU32 grey = IM_COL32(128, 128, 128, 255);

        const auto on = makeBookmarkLabels(all, 1900, 3);
        expect(on.size() == 2 && on[1].id == 1 && on[1].frequency == 6000000 && on[1].text == "Evening", "wrong label");
        expect(on[0].color == all[0].color && on[1].color == all[1].color, "a label without its list's color");
        const auto off = makeBookmarkLabels(all, 2000, 3);
        expect(off[0].color == all[0].color && off[1].color == grey, "a bookmark off the air is not grey");
    }

    void tooltip() {
        auto wbm = bookmark("Radio", 6000000);
        auto lines = bookmarkTooltip(wbm).lines;
        expect(bookmarkTooltip(wbm).title == "Radio" && lines.size() == 4 && lines[0] == "List: Stations" && lines[3] == "Mode: AM",
               "wrong tooltip of a plain bookmark");
        wbm.bookmark.startTime = 600;
        wbm.bookmark.endTime = 1830;
        wbm.bookmark.days[0] = wbm.bookmark.days[6] = false;
        wbm.bookmark.geoinfo = "Prague";
        wbm.bookmark.notes = "100% modulation";
        lines = bookmarkTooltip(wbm).lines;
        expect(lines.size() == 8 && lines[4] == "Time: 0600 - 1830 UTC" && lines[5] == "Days: -MTWTF-" &&
               lines[6] == "Geo info: Prague" && lines[7] == "Notes: 100% modulation", "wrong tooltip of a scheduled bookmark");
    }
}

int main() {
    try {
        labels();
        tooltip();
        return 0;
    }
    catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
