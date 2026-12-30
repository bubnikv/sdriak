#include <signal_path/vfo_passbands.h>

#include <signal_path/signal_path.h>

namespace sigpath {
    std::vector<std::pair<double, double>> vfoPassbands() {
        std::vector<std::pair<double, double>> passbands;
        const auto add = [&passbands](const std::string& name, const VfoState& vfo) {
            if (!vfoManager.isVFORouted(name)) { passbands.emplace_back(vfo.lowerOffset, vfo.upperOffset); }
        };
        const std::string& selected = tuningModel.selectedVfo();
        if (const auto* vfo = tuningModel.findVfo(selected)) { add(selected, vfo->state()); }
        for (const auto& [name, vfo] : tuningModel.vfos()) {
            if (name != selected) { add(name, vfo->state()); }
        }
        return passbands;
    }
}
