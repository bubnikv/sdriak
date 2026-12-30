// The whole Hermes module and the main window's play state, without a window,
// against a fake device on loopback: a device that never answers or falls
// silent must end Play with a reason instead of showing as playing.
#include "hermes.h" // brings in net.h before the Windows headers

#include "test_support.h"

#include <core.h>
#include <gui/gui.h>
#include <gui/ui_dispatcher.h>
#include <module.h>
#include <signal_path/signal_path.h>

#include <atomic>
#include <cstring>
#include <thread>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using test_support::expect;

    std::vector<hermes::Info> discovered;

    // Streams zero IQ between the start and stop commands, unless muted.
    class FakeDevice {
    public:
        FakeDevice() {
            for (port = 25100; port < 25110 && !m_socket; ++port) {
                try { m_socket = net::openudp("127.0.0.1", 1, "127.0.0.1", port); break; }
                catch (const std::exception&) {}
            }
            expect(bool(m_socket), "could not reserve a loopback port");
            m_worker = std::thread(&FakeDevice::run, this);
        }
        ~FakeDevice() {
            m_quit = true;
            m_worker.join();
        }

        int port = 0;
        std::atomic<bool> muted{false};
        std::atomic<bool> garbled{false}; // sends frames without their sync bytes
        std::atomic<int> endpoint{HERMES_IQ_ENDPOINT};
        std::atomic<bool> started{false}; // as commanded

    private:
        void run() {
            hermes::MetisUSBPacket iq{};
            iq.hdr.signature = htons(HERMES_METIS_SIGNATURE);
            iq.hdr.type = hermes::METIS_PKT_USB;
            net::Address client;
            while (!m_quit) {
                uint8_t data[2048];
                net::Address from;
                const int length = m_socket->recv(data, sizeof(data), false, 2, &from);
                if (length == sizeof(hermes::MetisControlPacket) && data[2] == hermes::METIS_PKT_CONTROL) {
                    started = (data[3] & hermes::METIS_CTRL_IQ) != 0;
                    client = from;
                }
                iq.endpoint = (uint8_t)endpoint;
                for (auto& frame : iq.frame) { memset(frame, garbled ? 0 : HERMES_HPSDR_USB_SYNC, 3); }
                if (started && !muted) { m_socket->send((uint8_t*)&iq, sizeof(iq), &client); }
            }
        }

        std::shared_ptr<net::Socket> m_socket;
        std::atomic<bool> m_quit{false};
        std::thread m_worker;
    };

    // One pass of the app loop per 5 ms. False if Play ended before the limit.
    bool staysPlaying(std::chrono::milliseconds limit) {
        const auto deadline = Clock::now() + limit;
        while (Clock::now() < deadline) {
            sigpath::sourceManager.uiTick();
            if (!gui::mainWindow.playbackRequested()) { return false; }
            std::this_thread::sleep_for(5ms);
        }
        return true;
    }

    bool waitFor(const std::atomic<bool>& flag, bool value) {
        const auto deadline = Clock::now() + 2s;
        while (flag != value && Clock::now() < deadline) { std::this_thread::sleep_for(2ms); }
        return flag == value;
    }

    void checkNoDevice() {
        gui::mainWindow.setPlayState(true);
        expect(!staysPlaying(500ms), "playing without a device");

        // The headless server hears the reason from its own tick.
        gui::mainWindow.setPlayState(true);
        expect(!sigpath::sourceManager.serverTick().playbackError.empty(), "the server was not told why");
    }

    void checkPlayAndStop(FakeDevice& device) {
        gui::mainWindow.setPlayState(true);
        expect(staysPlaying(500ms) && gui::mainWindow.isPlaying(), "a streaming device did not play");
        // Together longer than the silence that counts as a lost device.
        for (int gap = 0; gap < 2; ++gap) {
            device.muted = true;
            expect(staysPlaying(3s), "a short gap ended Play");
            device.muted = false;
            expect(staysPlaying(300ms), "Play did not survive a short gap");
        }
        gui::mainWindow.setPlayState(false);
        expect(waitFor(device.started, false), "Stop did not stop the device");
    }

    void checkDeviceFallsSilent(FakeDevice& device) {
        gui::mainWindow.setPlayState(true);
        expect(staysPlaying(500ms) && gui::mainWindow.isPlaying(), "a streaming device did not play");
        device.muted = true;
        expect(!staysPlaying(8s), "still playing 8 s after the device fell silent");
        expect(waitFor(device.started, false), "the device was not told to stop");
        device.muted = false;
    }

    void checkDeviceSendsGarbage(FakeDevice& device) {
        gui::mainWindow.setPlayState(true);
        expect(staysPlaying(500ms) && gui::mainWindow.isPlaying(), "a streaming device did not play");
        device.garbled = true;
        expect(!staysPlaying(8s), "still playing 8 s after the last valid IQ");
        device.garbled = false;
    }

    // Like the wideband samples of endpoint 4: not the receiver's IQ.
    void checkOtherEndpoint(FakeDevice& device) {
        device.endpoint = 4;
        gui::mainWindow.setPlayState(true);
        expect(staysPlaying(1s) && !gui::mainWindow.isPlaying(), "another endpoint was taken for IQ");
        expect(!staysPlaying(8s), "another endpoint kept Play alive");
        device.endpoint = HERMES_IQ_ENDPOINT;
    }

    void checkDeviceNeverAnswers(FakeDevice& device) {
        device.muted = true;
        gui::mainWindow.setPlayState(true);
        expect(staysPlaying(1s) && !gui::mainWindow.isPlaying(), "shown as playing before any IQ arrived");
        expect(!staysPlaying(8s), "still playing a device that never answered");

        // The next Play starts over.
        device.muted = false;
        gui::mainWindow.setPlayState(true);
        expect(staysPlaying(500ms) && gui::mainWindow.isPlaying(), "Play after a failure did not work");
        gui::mainWindow.setPlayState(false);
    }

    template <class Check>
    int report(const char* name, Check check) {
        int failed = 0;
        try {
            check();
            std::cout << "PASS " << name << '\n';
        }
        catch (const std::exception& e) {
            std::cout << "FAIL " << name << ": " << e.what() << '\n';
            failed = 1;
        }
        gui::mainWindow.setPlayState(false);
        return failed;
    }
}

namespace hermes {
    std::vector<Info> discover() { return discovered; }
}

// The groups wait for time limits, so CTest runs them in parallel.
int main(int argc, char** argv) {
    const std::string group = argc > 1 ? argv[1] : "all";
    const auto selected = [&](const char* name) { return group == "all" || group == name; };

    test_support::TemporaryDirectory root("hermes_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);
    gui::uiDispatcher().open(); // this is the UI thread

    // Runs, so that the module's output stream is read.
    dsp::stream<dsp::complex_t> noInput;
    sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                             [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
    sigpath::iqFrontEnd.start();

    FakeDevice device;
    _INIT_();

    auto* module = _CREATE_INSTANCE_("empty");
    sigpath::sourceManager.selectSource("Hermes");
    int failures = report("no device", checkNoDevice);
    _DELETE_INSTANCE_(module);

    hermes::Info info{};
    info.addr = net::Address("127.0.0.1", device.port);
    discovered.push_back(info);
    module = _CREATE_INSTANCE_("test");
    sigpath::sourceManager.selectSource("Hermes");
    if (selected("play")) { failures += report("play and stop", [&] { checkPlayAndStop(device); }); }
    if (selected("lost")) { failures += report("device falls silent", [&] { checkDeviceFallsSilent(device); }); }
    if (selected("garbage")) { failures += report("device sends garbage", [&] { checkDeviceSendsGarbage(device); }); }
    if (selected("endpoint")) { failures += report("other endpoint", [&] { checkOtherEndpoint(device); }); }
    if (selected("mute")) { failures += report("device never answers", [&] { checkDeviceNeverAnswers(device); }); }
    _DELETE_INSTANCE_(module);
    _END_();
    sigpath::iqFrontEnd.stop();
    gui::uiDispatcher().close();
    return failures ? 1 : 0;
}
