#include <gui/vfo_passbands.h>

#include <gui/gui.h>
#include <signal_path/signal_path.h>

namespace gui {
    std::vector<std::pair<double, double>> vfoPassbands() {
        std::vector<std::pair<double, double>> passbands;
        const auto add = [&passbands](const std::string& name, const ImGui::WaterfallVFO* vfo) {
            if (!sigpath::vfoManager.isVFORouted(name)) { passbands.emplace_back(vfo->lowerOffset, vfo->upperOffset); }
        };
        const std::string& selected = waterfall.selectedVFO;
        if (const auto* vfo = waterfall.getSelectedVFO()) { add(selected, vfo); }
        for (const auto& [name, vfo] : waterfall.vfos) {
            if (name != selected) { add(name, vfo); }
        }
        return passbands;
    }
}
