#pragma once
#include "bookmark.h"
#include <gui/spectrum_labels.h>
#include <vector>

// The ids are indices of the bookmarks. One that is off the air at this UTC time
// (HHMM) and day is grey.
std::vector<gui::SpectrumLabel> makeBookmarkLabels(const std::vector<WaterfallBookmark>& bookmarks, int now, int weekDay);

gui::SpectrumLabelTooltip bookmarkTooltip(const WaterfallBookmark& bookmark);
