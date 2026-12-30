// The rigctl client module connects and reconnects to a rig while the window
// draws no frame. The rig is a loopback socket.
#include <utils/net.h> // before windows.h

#include "frameless_ui.h"

#include <core.h>
#include <gui/app_suspension.h>
#include <gui/gui.h>
#include <module.h>
#include <signal_path/signal_path.h>

#include <future>
#include <memory>
#include <string>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(void* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    // Accepts the client and answers its first command, the frequency query.
    std::shared_ptr<net::Socket> acceptRig(net::Listener& listener, const std::string& frequency) {
        auto accepted = std::async(std::launch::async, [&] {
            auto peer = listener.accept(nullptr, 4000);
            expect(bool(peer), "the client did not connect to the rig");
            std::string command;
            const auto deadline = Clock::now() + 2s;
            while (command.find('\n') == std::string::npos) {
                expect(peer->isOpen() && Clock::now() < deadline, "the client did not ask for the frequency");
                uint8_t byte;
                if (peer->recv(&byte, 1, false, 20) > 0) { command += char(byte); }
            }
            expect(command == "f\n", "the client's first command is not the frequency query");
            const auto reply = frequency + "\n";
            peer->send(reinterpret_cast<const uint8_t*>(reply.data()), reply.size());
            return peer;
        });
        frameless_ui::passesUntil([&] { return accepted.wait_for(0s) == std::future_status::ready; }, 8s);
        return accepted.get();
    }

    double tunedFrequency = 0.0;

    bool showsFrequency(double frequency) {
        return frameless_ui::passesUntil([&] { return tunedFrequency == frequency; }, 2s);
    }

    void reconnectsWithoutFrames() {
        std::shared_ptr<net::Listener> listener;
        int port = 25200;
        for (; !listener && port < 25220; ++port) {
            try { listener = net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        expect(bool(listener), "could not reserve a loopback port");
        --port;

        test_support::TemporaryDirectory root("rigctl_client_module_tests_");
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());
        test_support::writeFile(root.path / "rigctl_client_config.json",
            (R"({"Rig":{"host":"127.0.0.1","port":)" + std::to_string(port) + "}}").c_str());

        dsp::stream<dsp::complex_t> noInput;
        SourceManager::SourceHandler source;
        source.ctx = nullptr;
        source.selectHandler = source.deselectHandler = source.menuHandler = source.startHandler = source.stopHandler = [](void*) {};
        source.tuneHandler = [](double, void*) {};
        source.stream = &noInput;
        sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        sigpath::sourceManager.registerSource("Test", &source);
        sigpath::sourceManager.selectSource("Test");

        EventHandler<double> retuned{[](double frequency, void*) { tunedFrequency = frequency; }, nullptr};
        sigpath::sourceManager.onRetune.bindHandler(&retuned);

        gui::uiDispatcher().open(); // this is the UI thread
        _INIT_();
        auto* module = _CREATE_INSTANCE_("Rig");
        module->postInit();
        {
            frameless_ui::Context context;
            // true: the sections are open.
            const auto draw = [] { gui::menu.draw(true); };
            frameless_ui::press("Test", "Start##_rigctl_cli_stop_Rig", draw);

            auto rig = acceptRig(*listener, "7100000");
            expect(showsFrequency(7100000), "the rig's frequency did not arrive without a frame");
            // Android restarts the UI in the same process; the modules live on.
            gui::uiDispatcher().close();
            gui::uiDispatcher().open();
            rig->close();
            rig = acceptRig(*listener, "7200000");
            expect(showsFrequency(7200000), "the client did not take over the rig after reconnecting");

            // A tune reaches the rig through the new connection.
            sigpath::sourceManager.tune(7250000);
            std::string command;
            expect(frameless_ui::passesUntil([&] {
                uint8_t byte;
                while (rig->recv(&byte, 1, false, 1) > 0) { command += char(byte); }
                return command.find("F 7250000") != std::string::npos;
            }, 2s), "the reconnected rig is not tuned");

            // A suspended app leaves a lost rig alone and resumes it later.
            gui::setAppSuspended(true);
            rig->close();
            const auto until = Clock::now() + 1500ms; // the first retry is due after 1 s
            frameless_ui::passesUntil([&] { return Clock::now() >= until; }, 2s);
            expect(!listener->accept(nullptr, 50), "the client reconnected while the app was suspended");
            gui::setAppSuspended(false);
            rig = acceptRig(*listener, "7300000");
            expect(showsFrequency(7300000), "the client did not take over the rig after a resume");

            module->disable();
            expect(frameless_ui::passesUntil([&] {
                uint8_t byte;
                rig->recv(&byte, 1, false, 1);
                return !rig->isOpen();
            }, 2s), "disabling the module did not disconnect the rig");
            gui::setAppSuspended(true);
            gui::setAppSuspended(false);
            const auto end = Clock::now() + 200ms;
            frameless_ui::passesUntil([&] { return Clock::now() >= end; }, 1s);
            expect(!listener->accept(nullptr, 50), "a resume connected a stopped client");
        }
        _DELETE_INSTANCE_(module);
        gui::uiDispatcher().close();
        _END_();
        sigpath::sourceManager.onRetune.unbindHandler(&retuned);
        sigpath::sourceManager.unregisterSource("Test");
        core::configManager.shutdown();
    }
}

int main() { return test_support::run("rigctl_client_module_tests", reconnectsWithoutFrames); }
