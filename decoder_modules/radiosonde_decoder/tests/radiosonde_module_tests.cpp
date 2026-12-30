// The radiosonde decoder takes over the result of opening a log file while the
// window draws no frame: a log that could not be opened is switched off.
#include "frameless_ui.h"

#include <core.h>
#include <gui/gui.h>
#include <module.h>
#include <signal_path/signal_path.h>

#include <filesystem>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(void* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using test_support::expect;

    void takesResultsWithoutFrames() {
        test_support::TemporaryDirectory root("radiosonde_module_tests_");
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());
        const auto directory = root.path / "logs";
        const auto track = directory / "track.gpx";
        const auto data = directory / "data.csv";
        test_support::writeFile(root.path / "radiosonde_decoder_config.json",
            json({ { "Sonde", { { "gpxPath", track.generic_string() }, { "ptuPath", data.generic_string() },
                                { "sondeType", 0 } } } }).dump().c_str());

        dsp::stream<dsp::complex_t> noInput;
        sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        gui::uiDispatcher().open(); // this is the UI thread
        _INIT_();
        auto* module = _CREATE_INSTANCE_("Sonde");
        module->postInit();
        {
            frameless_ui::Context context;
            const auto draw = [] { gui::menu.draw(true); };
            const auto toggle = [&] {
                frameless_ui::press("Test", "GPX track##_gpx_track_Sonde", draw);
                frameless_ui::press("Test", "Log data##_ptu_log_Sonde", draw);
            };
            const auto pass = [](std::chrono::milliseconds duration) {
                frameless_ui::passesUntil([] { return false; }, duration);
            };

            // The directory is missing, so both logs switch off again.
            toggle();
            pass(500ms);
            std::filesystem::create_directory(directory);
            // The next press switches them on, not off.
            toggle();
            pass(500ms);
            expect(std::filesystem::exists(track), "a track that could not be opened stayed switched on");
            expect(std::filesystem::exists(data), "a data log that could not be opened stayed switched on");
        }
        _DELETE_INSTANCE_(module);
        gui::uiDispatcher().close();
        _END_();
        core::configManager.shutdown();
    }
}

int main() { return test_support::run("radiosonde_module_tests", takesResultsWithoutFrames); }
