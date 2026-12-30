// Which spots are shown, until when, and what their tooltip says.
#include <spot_labels.h>

#include <cstdlib>
#include <iostream>

using namespace std::chrono_literals;

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    const std::chrono::system_clock::time_point kNow{ 1000000h };

    SpotSession::Entry entry(const char* label, std::chrono::seconds age, size_t source = 0) {
        return { { label, "OK1ABC", 14074000, kNow - age, "CQ", "JO70" }, source, 0 };
    }

    std::string shown(const SpotLabels& labels) {
        std::string result;
        for (const auto& label : labels.labels) { result += label.text + std::to_string(label.id) + " "; }
        return result;
    }
}

int main() {
    const auto colorOf = [](const SpotSession::Entry& entry) -> std::optional<uint32_t> {
        if (entry.source == 1) { return {}; }
        return 0xFF00FF00u + uint32_t(entry.source);
    };
    const SpotSession::View spots{ entry("Old", 31min), entry("Hidden", 1min, 1), entry("New", 1min), entry("Last", 29min, 2) };

    const auto labels = makeSpotLabels(spots, 30min, kNow, colorOf);
    check(shown(labels) == "New2 Last3 ", "Not the labels of the visible, recent spots, or ids that are not their indices");
    check(labels.labels[0].frequency == 14074000 && labels.labels[0].color == 0xFF00FF00u && labels.labels[1].color == 0xFF00FF02u,
          "A label without its frequency or its source's color");
    check(labels.expiry == kNow + 1min, "The first expiry is not that of the oldest label");

    check(shown(makeSpotLabels(spots, 30min, kNow + 1min, colorOf)) == "New2 Last3 ", "A spot disappeared at its lifetime, not after");
    check(shown(makeSpotLabels(spots, 30min, kNow + 61s, colorOf)) == "New2 ", "An expired spot stayed");
    check(!makeSpotLabels({}, 30min, kNow, colorOf).expiry, "An expiry without labels");

    const auto tooltip = spotTooltip(entry("OK2XYZ", 65s).spot, kNow);
    check(tooltip.title == "OK2XYZ" && tooltip.lines.size() == 5 && tooltip.lines[1] == "Location: JO70" &&
          tooltip.lines[2] == "Spotter: OK1ABC" && tooltip.lines[3] == "Last spotted: 1m 05s ago" && tooltip.lines[4] == "Comment: CQ",
          "Wrong tooltip");
    return 0;
}
