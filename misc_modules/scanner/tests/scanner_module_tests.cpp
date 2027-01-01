// The scanner goes on while the window draws no frame, at the same pace as
// with frames, and leaves the user's tuning alone until it is processed.
#include "frameless_ui.h"

#include <core.h>
#include <gui/gui.h>
#include <module.h>
#include <signal_path/signal_path.h>

#include <iostream>
#include <optional>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(void* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    int retunes = 0;

    // Retunes of the source while the app loop runs at 60 passes a second.
    int count(std::chrono::milliseconds duration, bool frames) {
        const int before = retunes;
        const auto end = Clock::now() + duration;
        auto next = Clock::now();
        while (Clock::now() < end) {
            gui::uiDispatcher().drain();
            if (frames) { gui::mainWindow.onFrameDraw.emit({}); }
            else { gui::mainWindow.serviceSourcesWithoutFrame(); }
            next += 16667us;
            std::this_thread::sleep_until(next);
        }
        return retunes - before;
    }

    // A server supplies the waterfall, with nothing to receive in 0-200 MHz.
    class ServerSpectrum : public SpectrumProvider {
    public:
        ServerSpectrum() {
            sigpath::iqFrontEnd.setSpectrumProvider(this);
            m_thread = std::thread([this] {
                while (!m_stop) {
                    SpectrumFrame frame;
                    frame.bins.assign(1024, -140.0f);
                    frame.spanHz = 200e6;
                    sigpath::iqFrontEnd.pushSpectrum(std::move(frame));
                    std::this_thread::sleep_for(50ms);
                }
            });
        }
        ~ServerSpectrum() override {
            m_stop = true;
            m_thread.join();
            sigpath::iqFrontEnd.setSpectrumProvider(nullptr);
        }
        std::string name() const override { return "Test"; }
        int binCount() const override { return 1024; }
        std::vector<double> zoomSpans() const override { return { 1e6 }; }
        void requestSpan(double) override {}
        bool available() const override { return true; }

    private:
        std::atomic<bool> m_stop{false};
        std::thread m_thread;
    };

    void scansWithoutFrames() {
        test_support::TemporaryDirectory root("scanner_module_tests_");
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());

        dsp::stream<dsp::complex_t> noInput;
        SourceManager::SourceHandler source;
        source.ctx = nullptr;
        source.selectHandler = source.deselectHandler = source.menuHandler = source.startHandler = source.stopHandler = [](void*) {};
        source.tuneHandler = [](double, void*) { ++retunes; };
        source.stream = &noInput;
        sigpath::iqFrontEnd.init(&noInput, 1000000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        sigpath::sourceManager.registerSource("Test", &source);
        sigpath::sourceManager.selectSource("Test");

        gui::uiDispatcher().open(); // this is the UI thread
        _INIT_();
        auto* module = _CREATE_INSTANCE_("Scanner");
        module->postInit();
        auto* vfo = sigpath::vfoManager.createVFO("Radio", ImGui::WaterfallVFO::REF_CENTER, 0, 10000, 10000, 10000, 10000, true);
        // Nothing to receive in 1 MHz of the 20 MHz to scan: each step retunes.
        frameless_ui::showSpan(90000000, 1000000, "Radio");
        {
            frameless_ui::Context context;
            std::optional<frameless_ui::EmptySpectrum> spectrum(std::in_place);
            const auto draw = [] { gui::menu.draw(true); };
            frameless_ui::press("Test", "Start##scanner_start", draw);

            const int withFrames = count(3s, true);
            const int withoutFrames = count(3s, false);
            std::cout << "retunes in 3 s: " << withFrames << " with frames, " << withoutFrames << " without\n";
            // Each step waits 250 ms for the tuning and then for a spectrum.
            expect(withFrames >= 6, "the scan is slow with frames");
            expect(withoutFrames >= 6, "the scan stops or is slow without frames");

            gui::freqSelect.frequencyChanged = true;
            expect(count(600ms, false) == 0, "the scanner tuned over the user's pending input");
            gui::freqSelect.frequencyChanged = false;
            expect(count(1s, false) > 0, "the scan did not go on after the user's input");

            spectrum.reset();
            {
                ServerSpectrum server;
                const int withServer = count(3s, false);
                std::cout << "retunes in 3 s: " << withServer << " without frames, server spectrum\n";
                expect(withServer >= 6, "the scan stops or is slow without frames on a server spectrum");
            }
            spectrum.emplace();

            // Android restarts the UI in the same process; that ends a scan.
            gui::uiDispatcher().close();
            gui::uiDispatcher().open();
            count(100ms, true);
            expect(count(700ms, true) == 0, "the scan survived a restart of the UI");
            // Start is offered again.
            frameless_ui::press("Test", "Start##scanner_start", draw);
            expect(count(1s, true) > 0, "the scan did not start again");
            module->disable();
            expect(count(700ms, true) == 0, "disabling the module did not stop the scan");
        }
        sigpath::vfoManager.deleteVFO(vfo);
        _DELETE_INSTANCE_(module);
        gui::uiDispatcher().close();
        _END_();
        sigpath::sourceManager.unregisterSource("Test");
        core::configManager.shutdown();
    }
}

int main() { return test_support::run("scanner_module_tests", scansWithoutFrames); }
