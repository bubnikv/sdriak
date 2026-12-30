// The WebSDR View module releases a receiver when the reception time is over,
// also while the window draws no frame. The receiver is a loopback socket.
#include <utils/net.h> // before windows.h

#include "frameless_ui.h"

#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <module.h>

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

    void stopsOnTimeWithoutFrames() {
        std::shared_ptr<net::Listener> listener;
        int port = 25180;
        for (; !listener && port < 25200; ++port) {
            try { listener = net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        expect(bool(listener), "could not reserve a loopback port");
        --port;

        test_support::TemporaryDirectory root("websdr_module_tests_");
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        test_support::writeFile(root.path / "websdr_view.json",
            (R"({"duration":1,"visible":true,"receivers":{"1":{"url":"127.0.0.1:)" + std::to_string(port) + R"(","loc":"Test"}}})").c_str());

        gui::uiDispatcher().open(); // this is the UI thread
        _INIT_();
        auto* module = _CREATE_INSTANCE_("WebSDR");
        module->postInit();
        {
            frameless_ui::Context context;
            const auto draw = [] { gui::mainWindow.onFrameDraw.emit({}); };
            const auto started = Clock::now();
            frameless_ui::press("WebSDR: Test##websdr_view_1", "Start all", draw);

            // The receiver never answers, so only the module can end this.
            const auto peer = listener->accept(nullptr, 2000);
            expect(bool(peer), "Start all did not connect to the receiver");
            const bool closed = frameless_ui::passesUntil([&] {
                uint8_t data[256];
                peer->recv(data, sizeof data, false, 1);
                return !peer->isOpen();
            }, 3s);
            const auto elapsed = Clock::now() - started;
            expect(closed, "the receiver stayed connected after the reception time");
            expect(elapsed >= 900ms, "the receiver was released too early");
        }
        _DELETE_INSTANCE_(module);
        gui::uiDispatcher().close();
        _END_();
    }
}

int main() { return test_support::run("websdr_module_tests", stopsOnTimeWithoutFrames); }
