#pragma once

#include "gps_log.h"
#include <imgui.h>

class FalconGpsLogView {
public:
    void draw(FalconGpsLog& gpsLog) {
        if (ImGui::BeginTabBar("Falcon9Tabs")) {
            if (ImGui::BeginTabItem("GPS")) {
                if (ImGui::Button("Clear logs##GPSClear")) {
                    gpsLog.clear();
                    displayedLogs.clear();
                    droppedLines = 0;
                }
                auto batch = gpsLog.tryTake();
                droppedLines += batch.dropped;
                for (size_t i = 0; i < batch.count; ++i) {
                    if (displayedLogs.size() == FalconGpsLog::DisplayLines) { displayedLogs.pop_front(); }
                    displayedLogs.emplace_back(std::move(batch.lines[i]));
                }
                if (droppedLines) { ImGui::Text("Skipped %llu lines", static_cast<unsigned long long>(droppedLines)); }
                if (ImGui::BeginChild("GPSChild")) {
                    const bool follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - ImGui::GetTextLineHeight();
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(displayedLogs.size()), ImGui::GetTextLineHeightWithSpacing());
                    while (clipper.Step()) {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                            const auto& line = displayedLogs[i];
                            ImGui::TextUnformatted(line.data(), line.data() + line.size());
                        }
                    }
                    if (follow && batch.count) { ImGui::SetScrollY(ImGui::GetCursorPosY()); }
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("STMM1A")) { ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("STMM1B")) { ImGui::EndTabItem(); }
            if (ImGui::BeginTabItem("STMM1C")) { ImGui::EndTabItem(); }
            ImGui::EndTabBar();
        }
    }

private:
    std::deque<std::string> displayedLogs;
    uint64_t droppedLines = 0;
};
