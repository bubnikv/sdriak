// What ends up on disk: name, format and content of audio and baseband
// recordings that another module starts and stops.
#include "frameless_ui.h"
#include "test_support.h"

#include <core.h>
#include <module.h>
#include <radio_interface.h>
#include <recorder_interface.h>
#include <signal_path/signal_path.h>
#include <utils/wav.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

// Defined by the module's main.cpp.
MOD_EXPORT void _INIT_();
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance);
MOD_EXPORT void _END_();

namespace {
    using test_support::expect;

    constexpr int kBlock = 480;

    struct Wave {
        wav::FormatHeader format{};
        std::vector<float> samples;
    };

    Wave readWave(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        if (!file) { throw std::runtime_error("no recording at " + path.string()); }
        const std::vector<char> data((std::istreambuf_iterator<char>(file)), {});
        Wave wave;
        for (size_t at = 12; at + 8 <= data.size();) {
            uint32_t size;
            std::memcpy(&size, &data[at + 4], 4);
            if (at + 8 + size > data.size()) { throw std::runtime_error("a recording was not closed: " + path.string()); }
            if (!std::memcmp(&data[at], "fmt ", 4)) { std::memcpy(&wave.format, &data[at + 8], sizeof(wave.format)); }
            if (!std::memcmp(&data[at], "data", 4)) {
                wave.samples.resize(size / sizeof(float));
                std::memcpy(wave.samples.data(), &data[at + 8], wave.samples.size() * sizeof(float));
            }
            at += 8 + size + (size & 1);
        }
        return wave;
    }

    void expectWave(const Wave& wave, int channels, int rate, int blocks, float first, float second, const std::string& what) {
        const auto check = [&](bool condition, const std::string& detail) {
            if (!condition) { throw std::runtime_error(what + ": " + detail); }
        };
        check(wave.format.codec == wav::CODEC_FLOAT && wave.format.bitDepth == 32, "not 32-bit float");
        check(wave.format.channelCount == channels, std::to_string(wave.format.channelCount) + " channels");
        check(wave.format.sampleRate == (uint32_t)rate, std::to_string(wave.format.sampleRate) + " Hz");
        check(wave.samples.size() == (size_t)(blocks * kBlock * channels), std::to_string(wave.samples.size()) + " values");
        for (size_t i = 0; i < wave.samples.size(); ++i) {
            check(std::fabs(wave.samples[i] - (i % channels ? second : first)) < 1e-5f, "wrong value");
        }
    }

    template <class T>
    void send(dsp::stream<T>& stream, float first, float second, int blocks) {
        for (int b = 0; b < blocks; ++b) {
            std::fill_n(stream.writeBuf, kBlock, T{ first, second });
            expect(stream.swap(kBlock), "the stream was stopped");
        }
        // The blocks behind it are still at the last ones.
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    void command(const char* recorder, int code, int value = 0) {
        core::modComManager.callInterface(recorder, code, &value, nullptr);
    }

    int mode(const char* recorder) {
        int value = -1;
        core::modComManager.callInterface(recorder, RECORDER_IFACE_CMD_GET_MODE, nullptr, &value);
        return value;
    }

    // Runs the action while another thread, such as rigctl's, is inside a call
    // of a module interface and goes on to call the recorder.
    template <class Action>
    void duringInterfaceCall(const char* recorder, const std::string& what, Action&& action) {
        struct Call {
            const char* recorder;
            std::promise<void> entered;
        } call{ recorder, {} };
        core::modComManager.registerInterface("test", "Caller", [](int, void*, void*, void* ctx) {
            auto& call = *static_cast<Call*>(ctx);
            call.entered.set_value();
            // The action gets to its first lock.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            mode(call.recorder);
        }, &call);
        std::promise<void> done;
        std::thread watchdog([&, finished = done.get_future()] {
            if (finished.wait_for(std::chrono::seconds(10)) == std::future_status::ready) { return; }
            std::cerr << "recorder_module_tests: deadlock: " << what << std::endl;
            std::_Exit(1);
        });
        std::thread caller([] { core::modComManager.callInterface("Caller", 0, nullptr, nullptr); });
        call.entered.get_future().wait();
        action();
        caller.join();
        done.set_value();
        watchdog.join();
        core::modComManager.unregisterInterface("Caller");
    }

    void records() {
        test_support::TemporaryDirectory root("recorder_module_tests_");
        const auto recordings = root.path / "recordings";
        core::args.define('r', "root", "", root.path.string());
        core::args.define('s', "server", "", false);
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());
        test_support::writeFile(root.path / "recorder_config.json", R"json({
            "Stereo": {"mode": 1, "nameTemplate": "$t_$f_$r", "sampleType": 3, "audioStream": "Radio"},
            "Mono": {"mode": 1, "nameTemplate": "mono_$t_$f_$r", "sampleType": 3, "audioStream": "Radio",
                     "stereo": false, "ignoreSilence": true, "audioVolume": 0.5}
        })json");

        dsp::stream<dsp::complex_t> iq;
        sigpath::iqFrontEnd.init(&iq, 96000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        sigpath::iqFrontEnd.start();

        // A receiver: its audio stream has the name of its VFO.
        sigpath::tuningModel.setCenterFrequency(7e6);
        auto* vfo = sigpath::vfoManager.createVFO("Radio", VfoTuning::REF_LOWER, 10e3, 3000, 12000, 3000, 3000, true);
        core::modComManager.registerInterface("radio", "Radio", [](int code, void*, void* out, void*) {
            if (code == RADIO_IFACE_CMD_GET_MODE) { *static_cast<int*>(out) = RADIO_IFACE_MODE_USB; }
        }, nullptr);
        dsp::stream<dsp::stereo_t> audio;
        EventHandler<float> rateChanged{ [](float, void*) {}, nullptr };
        SinkManager::Stream stream(&audio, &rateChanged, 48000);
        sigpath::sinkManager.registerStream("Radio", &stream);

        _INIT_();
        ModuleManager::Instance* recorders[] = { _CREATE_INSTANCE_("Stereo"), _CREATE_INSTANCE_("Mono") };
        for (auto* recorder : recorders) { recorder->postInit(); }
        stream.start();

        // Two recordings of one stream. Before the start nothing is kept.
        send(audio, 0.9f, 0.9f, 2);
        {
            frameless_ui::Context context;
            duringInterfaceCall("Stereo", "Record pressed", [] {
                frameless_ui::press("Test", "Record##_recorder_rec_Stereo", [] { gui::menu.draw(true); });
            });
        }
        command("Mono", RECORDER_IFACE_CMD_START);
        command("Stereo", RECORDER_IFACE_CMD_SET_MODE, RECORDER_MODE_BASEBAND);
        expect(mode("Stereo") == RECORDER_MODE_AUDIO, "the mode changed during a recording");
        send(audio, 0.5f, 0.25f, 3);
        send(audio, 0.0f, 0.0f, 2);
        command("Mono", RECORDER_IFACE_CMD_STOP);
        // The frequency in the name is the one at the start.
        vfo->setOffset(20e3);
        auto wave = readWave(recordings / "mono_audio_7010000Hz_USB.wav");
        // The volume applies squared; silence is left out.
        expectWave(wave, 1, 48000, 3, 0.375f * 0.25f, 0, "mono recording");
        send(audio, 0.5f, 0.25f, 1);
        command("Stereo", RECORDER_IFACE_CMD_STOP);
        send(audio, 0.9f, 0.9f, 1);
        wave = readWave(recordings / "audio_7010000Hz_USB.wav");
        expect(wave.samples.size() == 6 * kBlock * 2, "the stereo recording has another length");
        wave.samples.erase(wave.samples.begin() + 3 * kBlock * 2, wave.samples.begin() + 5 * kBlock * 2);
        expectWave(wave, 2, 48000, 4, 0.5f, 0.25f, "stereo recording");

        // A receiver that goes away closes its recording.
        command("Stereo", RECORDER_IFACE_CMD_START);
        send(audio, 0.5f, 0.25f, 2);
        sigpath::sinkManager.unregisterStream("Radio");
        core::modComManager.unregisterInterface("Radio");
        sigpath::vfoManager.deleteVFO(vfo);
        expectWave(readWave(recordings / "audio_7020000Hz_USB.wav"), 2, 48000, 2, 0.5f, 0.25f, "removed receiver");
        command("Stereo", RECORDER_IFACE_CMD_START); // no stream: does nothing

        command("Stereo", RECORDER_IFACE_CMD_SET_MODE, RECORDER_MODE_BASEBAND);
        expect(mode("Stereo") == RECORDER_MODE_BASEBAND, "the mode did not change");
        command("Stereo", RECORDER_IFACE_CMD_START);
        send(iq, 0.5f, -0.25f, 3);
        command("Stereo", RECORDER_IFACE_CMD_STOP);
        send(iq, 0.9f, 0.9f, 1);
        expectWave(readWave(recordings / "baseband_7000000Hz_IQ.wav"), 2, 96000, 3, 0.5f, -0.25f, "baseband recording");
        const auto files = std::distance(std::filesystem::directory_iterator(recordings), {});
        expect(files == 4, "another number of recordings");

        duringInterfaceCall("Stereo", "recorder removed", [&] { _DELETE_INSTANCE_(recorders[0]); });
        _DELETE_INSTANCE_(recorders[1]);
        sigpath::iqFrontEnd.stop();
        _END_();
        core::configManager.shutdown();
    }
}

int main() { return test_support::run("recorder_module_tests", records); }
