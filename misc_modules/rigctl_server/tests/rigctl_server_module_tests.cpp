// What a Hamlib client gets from the rigctl server: replies at once from the
// network thread, while tuning, mode and recorder change on the UI thread.
#include <utils/net.h> // before windows.h

#include "frameless_ui.h"

#include <core.h>
#include <gui/tuning_display.h>
#include <gui/ui_dispatcher.h>
#include <module.h>
#include <radio_interface.h>
#include <recorder_interface.h>
#include <signal_path/signal_path.h>

#include <memory>
#include <string>
#include <vector>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(void* instance);
MOD_EXPORT void _END_();

namespace {
    constexpr double kCentre = 7e6;

    void same(const std::string& value, const std::string& wanted, const std::string& what) {
        if (value != wanted) { throw std::runtime_error(what + ": \"" + value + "\", expected \"" + wanted + "\""); }
    }

    // Applies what the network thread queued for the UI thread.
    void ui() { gui::uiDispatcher().drain(); }

    class Client {
    public:
        explicit Client(int port) : m_socket(net::connect("127.0.0.1", port)) {}

        // The reply's lines, joined with a space.
        std::string ask(const std::string& command, int lines = 1) {
            m_socket->sendstr(command + "\n");
            std::string reply;
            for (int i = 0; i < lines; ++i) {
                std::string line;
                if (m_socket->recvline(line, 0, 2000) <= 0) { return reply + "<no reply>"; }
                reply += (i ? " " : "") + line;
            }
            return reply;
        }
        void expect(const std::string& command, const std::string& reply, int lines = 1) {
            same(ask(command, lines), reply, command);
        }

    private:
        std::shared_ptr<net::Socket> m_socket;
    };

    // Stands in for a radio or a recorder: remembers the commands it was sent.
    struct Module {
        std::vector<int> commands;
        int mode = RADIO_IFACE_MODE_AM;
        VFOManager::VFO* vfo = nullptr;

        static void handle(int code, void* in, void* out, void* ctx) {
            auto& self = *static_cast<Module*>(ctx);
            if (!self.vfo) { self.commands.push_back(code); }
            else if (code == RADIO_IFACE_CMD_GET_MODE) { *static_cast<int*>(out) = self.mode; }
            else if (code == RADIO_IFACE_CMD_SET_MODE) { self.mode = *static_cast<int*>(in); }
            else if (code == RADIO_IFACE_CMD_SET_BANDWIDTH) { self.vfo->setBandwidth(*static_cast<float*>(in)); }
        }
    };

    void tuning(Client& client, VFOManager::VFO* vfo) {
        client.expect("f", "7010000");
        client.expect("F 7020000", "RPRT 0");
        client.expect("f", "7020000"); // the UI thread has not tuned yet
        test_support::expect(vfo->getOffset() == 10e3, "the network thread tuned the VFO");
        ui();
        test_support::expect(vfo->getOffset() == 20e3, "the VFO was not tuned");
        client.expect("f", "7020000");

        // Past the span, the centre moves; the client sees one frequency.
        client.expect("\\set_freq 14074000.000000", "RPRT 0");
        ui();
        test_support::expect(sigpath::tuningModel.centerFrequency() != kCentre, "the centre did not follow");
        client.expect("\\get_freq", "14074000");

        // Clients in VFO mode name the VFO.
        client.expect("F VFOA 14080000", "RPRT 0");
        ui();
        client.expect("f currVFO", "14080000");
        client.expect("F 14080000\r", "RPRT 0"); // typed in telnet
        ui();
        client.expect("f", "14080000");
        client.expect("V VFOA", "RPRT 0");
        client.expect("V nonsense", "RPRT -1");
    }

    void refusedCommands(Client& client) {
        client.expect("F", "RPRT -1");
        client.expect("F 7000000 1", "RPRT -1");
        client.expect("F abc", "RPRT -1");
        client.expect("F 99999999999999999999", "RPRT -1");
        for (const char* command : { "F 7020000oops", "F 7020000.5oops", "F 7020000.1.2", "F -7020000", "F .", "F 7e6" }) {
            client.expect(command, "RPRT -1");
        }
        client.expect("M USB", "RPRT -1");
        client.expect("M NONSENSE 0", "RPRT -1");
        client.expect("M USB wide", "RPRT -1");
        client.expect("\\nonsense", "RPRT -4");
        ui();
        client.expect("f", "14080000"); // still served, and nothing changed
    }

    void modes(Client& client, Module& radio) {
        client.expect("m", "AM 10000", 2);
        client.expect("M USB 2700", "RPRT 0");
        client.expect("m", "USB 2700", 2);
        test_support::expect(radio.mode == RADIO_IFACE_MODE_AM, "the network thread changed the mode");
        ui();
        test_support::expect(radio.mode == RADIO_IFACE_MODE_USB && radio.vfo->getBandwidth() == 2700, "mode or bandwidth not set");
        client.expect("m", "USB 2700", 2);
        // Hamlib's name of narrow FM; no bandwidth means the present one.
        client.expect("M FM 0", "RPRT 0");
        ui();
        test_support::expect(radio.mode == RADIO_IFACE_MODE_NFM && radio.vfo->getBandwidth() == 2700, "FM is not narrow FM");
        client.expect("m", "FM 2700", 2);
        // Every mode that is offered is accepted.
        std::string offered = client.ask("M ?") + " ";
        int count = 0;
        for (size_t end; (end = offered.find(' ')) != std::string::npos; offered.erase(0, end + 1), ++count) {
            client.expect("M " + offered.substr(0, end) + " 0", "RPRT 0");
        }
        test_support::expect(count == _RADIO_IFACE_MODE_COUNT, "not every mode is offered");
        ui();
    }

    void recording(Client& client, Module& recorder) {
        client.expect("AOS", "RPRT 0");
        client.expect("\\recorder_stop", "RPRT 0");
        test_support::expect(recorder.commands.empty(), "the network thread used the recorder");
        ui();
        test_support::expect(recorder.commands == std::vector<int>{ RECORDER_IFACE_CMD_START, RECORDER_IFACE_CMD_STOP },
                             "the recorder did not get start and stop");
    }

    void servesHamlibClients() {
        int port = 0;
        for (int p = 25240; !port && p < 25260; ++p) {
            try { net::listen("127.0.0.1", p)->stop(); port = p; }
            catch (const std::exception&) {}
        }
        test_support::expect(port, "could not reserve a loopback port");

        test_support::TemporaryDirectory root("rigctl_server_module_tests_");
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());
        const std::string common = R"json("host":"127.0.0.1","autoStart":true,"vfo":"Radio","recording":true,"port":)json";
        test_support::writeFile(root.path / "rigctl_server_config.json",
                                ("{\"Rigctl\":{" + common + std::to_string(port) + "}}").c_str());

        dsp::stream<dsp::complex_t> noInput;
        sigpath::iqFrontEnd.init(&noInput, 100000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        gui::connectTuningDisplay();
        const auto create = [](const char* name, double offset) {
            return sigpath::vfoManager.createVFO(name, VfoTuning::REF_CENTER, offset, 10000, 10000, 500, 10000, false);
        };
        // "Aux" comes first by name: the configured VFO is used all the same.
        auto* aux = create("Aux", -30e3);
        auto* vfo = create("Radio", 10e3);
        frameless_ui::showSpan(kCentre, 100000, "Radio");

        Module radio, recorder;
        radio.vfo = vfo;
        core::modComManager.registerInterface("radio", "Radio", Module::handle, &radio);
        core::modComManager.registerInterface("recorder", "Recorder", Module::handle, &recorder);
        ModuleManager::ModuleInfo_t recorderInfo{ "recorder", "", "", 0, 0, 0, -1 };
        ModuleManager::Instance_t recorderInstance{};
        recorderInstance.module.info = &recorderInfo;
        core::moduleManager.instances["Recorder"] = recorderInstance;

        gui::uiDispatcher().open(); // this is the UI thread
        _INIT_();
        auto* module = _CREATE_INSTANCE_("Rigctl");
        module->postInit(); // listens
        {
            Client client(port);
            tuning(client, vfo);
            refusedCommands(client);
            modes(client, radio);
            recording(client, recorder);
        }
        {
            // The next client, after the first one left. Its VFO goes away.
            Client client(port);
            client.expect("f", "14080000");
            core::modComManager.unregisterInterface("Radio");
            sigpath::vfoManager.deleteVFO(vfo);
            const double offset = aux->getOffset();
            client.expect("f", std::to_string((long long)(sigpath::tuningModel.centerFrequency() + offset)));
            client.expect("m", "RAW 10000", 2);
        }
        _DELETE_INSTANCE_(module);
        core::moduleManager.instances.erase("Recorder");
        core::modComManager.unregisterInterface("Recorder");
        sigpath::vfoManager.deleteVFO(aux);
        gui::uiDispatcher().close();
        _END_();
        core::configManager.shutdown();
    }
}

int main() { return test_support::run("rigctl_server_module_tests", servesHamlibClients); }
