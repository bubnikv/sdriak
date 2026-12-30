#include "bookmark_labels.h"
#include "schedule.h"
#include <radio_interface.h>
#include <utils/freq_formatting.h>
#include <cstdio>

std::vector<gui::SpectrumLabel> makeBookmarkLabels(const std::vector<WaterfallBookmark>& bookmarks, int now, int weekDay) {
    std::vector<gui::SpectrumLabel> labels;
    labels.reserve(bookmarks.size());
    for (size_t i = 0; i < bookmarks.size(); ++i) {
        const auto& bm = bookmarks[i];
        const ImU32 color = bookmarkOnline(bm.bookmark, now, weekDay) ? bm.color : IM_COL32(128, 128, 128, 255);
        labels.push_back({ i, bm.bookmark.frequency, bm.bookmarkName, color });
    }
    return labels;
}

gui::SpectrumLabelTooltip bookmarkTooltip(const WaterfallBookmark& wbm) {
    const auto& bm = wbm.bookmark;
    gui::SpectrumLabelTooltip tooltip{ wbm.bookmarkName, {
        "List: " + wbm.listName,
        "Frequency: " + utils::formatFreq(bm.frequency),
        "Bandwidth: " + utils::formatFreq(bm.bandwidth),
        std::string("Mode: ") + radioModeName(bm.mode),
    } };
    if (bm.startTime != 0 || bm.endTime != 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Time: %04d - %04d UTC", bm.startTime, bm.endTime);
        tooltip.lines.push_back(buf);
    }
    std::string days = "SMTWTFS";
    bool allDays = true;
    for (int i = 0; i < 7; i++) {
        if (bm.days[i]) { continue; }
        days[i] = '-';
        allDays = false;
    }
    if (!allDays) { tooltip.lines.push_back("Days: " + days); }
    if (!bm.geoinfo.empty()) { tooltip.lines.push_back("Geo info: " + bm.geoinfo); }
    if (!bm.notes.empty()) { tooltip.lines.push_back("Notes: " + bm.notes); }
    return tooltip;
}
