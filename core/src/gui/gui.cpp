#include <gui/gui.h>
#include <gui/spectrum_labels.h>
#include <signal_path/signal_path.h>

namespace gui {
    MainWindow mainWindow;
    ImGui::WaterFall waterfall(&sigpath::tuningModel, &spectrumLabels());
    FrequencySelect freqSelect;
    ThemeManager themeManager;
    Menu menu;
};
