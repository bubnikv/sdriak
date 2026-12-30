#include <gui/gui.h>
#include <signal_path/signal_path.h>

namespace gui {
    MainWindow mainWindow;
    ImGui::WaterFall waterfall(&sigpath::tuningModel);
    FrequencySelect freqSelect;
    ThemeManager themeManager;
    Menu menu;
};
