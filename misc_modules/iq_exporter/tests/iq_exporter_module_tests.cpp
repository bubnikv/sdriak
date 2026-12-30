// The IQ exporter ends a closed or failed export while the window draws no
// frame, so that it can be started again. The receiver is a loopback socket.
#include <utils/net.h> // before windows.h

#include "frameless_ui.h"

#include <core.h>
#include <gui/gui.h>
#include <module.h>
#include <signal_path/signal_path.h>

#include <memory>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(void* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    void pass(std::chrono::milliseconds duration) {
        const auto end = Clock::now() + duration;
        frameless_ui::passesUntil([&] { return Clock::now() >= end; }, duration + 1s);
    }

    void endsExportsWithoutFrames() {
        std::shared_ptr<net::Listener> listener;
        int port = 25220;
        for (; !listener && port < 25240; ++port) {
            try { listener = net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        expect(bool(listener), "could not reserve a loopback port");
        --port;

        test_support::TemporaryDirectory root("iq_exporter_module_tests_");
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        test_support::writeFile(root.path / "iq_exporter_config.json",
            (R"json({"Export":{"mode":"Baseband","protocol":"TCP (Client)","host":"127.0.0.1","running":true,"port":)json" +
             std::to_string(port) + "}}").c_str());

        dsp::stream<dsp::complex_t> noInput;
        sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        gui::uiDispatcher().open(); // this is the UI thread
        _INIT_();
        auto* module = _CREATE_INSTANCE_("Export"); // starts the export
        module->postInit();
        {
            frameless_ui::Context context;
            const auto draw = [] { gui::menu.draw(true); };
            const char* const start = "Start##iq_exporter_start_Export";

            auto peer = listener->accept(nullptr, 2000);
            expect(bool(peer), "the export did not connect");
            pass(600ms);
            expect(peer->isOpen(), "a running export was ended");
            peer->close();
            pass(1s);
            frameless_ui::press("Test", start, draw);
            peer = listener->accept(nullptr, 2000);
            expect(bool(peer), "a closed export was not ended without a frame");

            // Nobody listens: the export fails, and Start is offered again.
            peer->close();
            listener->stop();
            pass(1s);
            frameless_ui::press("Test", start, draw);
            pass(4s); // Windows retries a refused connection for about 2 s
            listener = net::listen("127.0.0.1", port);
            frameless_ui::press("Test", start, draw);
            peer = listener->accept(nullptr, 2000);
            expect(bool(peer), "a failed export was not ended without a frame");

            module->disable();
            expect(frameless_ui::passesUntil([&] {
                uint8_t byte;
                peer->recv(&byte, 1, false, 1);
                return !peer->isOpen();
            }, 2s), "disabling the module did not end the export");
        }
        _DELETE_INSTANCE_(module);
        gui::uiDispatcher().close();
        _END_();
    }
}

int main() { return test_support::run("iq_exporter_module_tests", endsExportsWithoutFrames); }
