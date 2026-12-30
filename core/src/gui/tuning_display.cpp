#include <gui/tuning_display.h>

#include <core.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>

#include <limits>
#include <string>

namespace gui {
    namespace {
        bool inputPending() { return waterfall.centerFreqMoved || freqSelect.frequencyChanged; }

        void showCenter(double frequency) {
            if (waterfall.getCenterFrequency() == frequency) { return; }
            waterfall.setCenterFrequency(frequency);
            const auto* vfo = sigpath::tuningModel.findVfo(sigpath::tuningModel.selectedVfo());
            const double selectedFrequency = frequency + (vfo ? vfo->state().offset : 0.0);
            if (selectedFrequency < double(std::numeric_limits<int64_t>::max())) {
                freqSelect.setFrequency(selectedFrequency);
            }
            core::configManager.edit().set("frequency", frequency);
        }

        EventHandler<std::string> vfoAdded{ [](std::string name, void*) {
            waterfall.addVFO(name, *sigpath::tuningModel.findVfo(name));
        }, nullptr };
        EventHandler<int> fftRestart{ [](int size, void*) { waterfall.setRawFFTSize(size); }, nullptr };
        EventHandler<std::string> vfoRemove{ [](std::string name, void*) { waterfall.removeVFO(name); }, nullptr };
    }

    void connectTuningDisplay() {
        static bool connected = false;
        if (connected) { return; }
        connected = true;
        sigpath::sourceManager.setDisplay({ inputPending, showCenter });
        for (const auto& [name, vfo] : sigpath::tuningModel.vfos()) { waterfall.addVFO(name, *vfo); }
        sigpath::iqFrontEnd.onFFTRestart.bindHandler(&fftRestart);
        sigpath::tuningModel.onVfoAdded.bindHandler(&vfoAdded);
        sigpath::tuningModel.onVfoRemove.bindHandler(&vfoRemove);
    }
}
