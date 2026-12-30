// The whole File source module and the play state it reports to, without a
// window: Play is locked until a recording is open, a Play requested earlier
// (autostart, rigctl) waits for it, and a file that cannot be read ends it with
// a reason.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "test_support.h"

#include <config.h>
#include <core.h>
#include <gui/ui_dispatcher.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <utils/wav.h>

#include <functional>
#include <thread>

// Defined by the module's main.cpp.
extern ConfigManager config;
MOD_EXPORT void _INIT_();
MOD_EXPORT void* _CREATE_INSTANCE_(std::string name);
MOD_EXPORT void _DELETE_INSTANCE_(void* instance);
MOD_EXPORT void _END_();

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using State = sources::PlaybackSession::State;
    using test_support::expect;

    auto& session = sources::playbackSession();

    // Passes of the app loop, one per 5 ms, until the condition holds.
    bool reaches(const std::function<bool()>& condition, std::chrono::milliseconds limit = 5s) {
        const auto deadline = Clock::now() + limit;
        while (!condition() && Clock::now() < deadline) {
            gui::uiDispatcher().drain();
            sigpath::sourceManager.uiTick();
            std::this_thread::sleep_for(5ms);
        }
        return condition();
    }

    bool reaches(State state) {
        return reaches([=] { return session.state() == state; });
    }

    // The module with this recording configured, as the selected source.
    struct SelectedFile {
        explicit SelectedFile(const std::string& path) {
            config.edit().set("path", path);
            module = _CREATE_INSTANCE_("test");
            sigpath::sourceManager.selectSource("File");
        }
        ~SelectedFile() {
            sigpath::sourceManager.selectSource("Other");
            _DELETE_INSTANCE_(module);
        }
        void* module;
    };

    void checkRecording(const std::string& path) {
        SelectedFile file(path);
        expect(session.playLocked, "Play is enabled before the recording is open");
        expect(sigpath::tuningModel.centerLocked(), "the centre of a recording can be dragged away");

        // Autostart does not wait for the recording.
        session.play();
        expect(session.starting(), "Play did not wait for the recording");
        expect(reaches(State::Playing), "the opened recording does not play");
        expect(!session.playLocked, "Play is locked with an open recording");

        session.stop();
        expect(session.state() == State::Stopped && session.failure().empty(), "Stop did not stop, or left a failure");
        session.play();
        expect(reaches(State::Playing), "the second Play does not play");

        sigpath::sourceManager.selectSource("Other");
        expect(session.state() == State::Stopped, "selecting another source did not stop the play");
        expect(!sigpath::tuningModel.centerLocked(), "the next source's centre is left locked");
    }

    // Play fails with a reason, and stays locked.
    void checkFailure(const std::string& path, const std::string& reason) {
        SelectedFile file(path);
        session.play();
        expect(reaches(State::Stopped), "playing without a recording");
        expect(session.failure().find(reason) != std::string::npos, ("unexpected reason: " + session.failure()).c_str());
        expect(session.playLocked, "Play is enabled without a recording");
        sigpath::sourceManager.selectSource("Other");
        expect(!session.playLocked, "the next source is left locked");
    }

    template <class Check>
    int report(const char* name, Check check) {
        try {
            check();
            std::cout << "PASS " << name << '\n';
            return 0;
        }
        catch (const std::exception& e) {
            std::cout << "FAIL " << name << ": " << e.what() << '\n';
            session.stop();
            return 1;
        }
    }
}

int main() {
    test_support::TemporaryDirectory root("file_source_module_tests_");
    core::args.define('r', "root", "", root.path.string());
    core::args.define('s', "server", "", false);

    const auto recording = (root.path / "baseband_7100000Hz.wav").string();
    wav::Writer writer(2, 48000, wav::FORMAT_WAV, wav::SAMP_TYPE_INT16);
    if (!writer.open(recording)) { std::cout << "could not create the recording\n"; return 1; }
    const std::vector<float> samples(2 * 960, 0.25f); // 20 ms
    writer.write(const_cast<float*>(samples.data()), 960);
    writer.close();
    const auto broken = (root.path / "broken.wav").string();
    test_support::writeFile(broken, "not a recording");

    gui::uiDispatcher().open(); // this is the UI thread

    // Reads the source's samples, as in the application.
    dsp::stream<dsp::complex_t> noInput;
    sigpath::iqFrontEnd.init(&noInput, 48000, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                             [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
    sigpath::iqFrontEnd.start();

    SourceManager::SourceHandler other;
    other.ctx = nullptr;
    other.selectHandler = other.deselectHandler = other.menuHandler = other.startHandler = other.stopHandler = [](void*) {};
    other.tuneHandler = [](double, void*) {};
    other.stream = &noInput;
    sigpath::sourceManager.registerSource("Other", &other);
    sigpath::sourceManager.selectSource("Other");

    _INIT_();
    int failures = report("recording", [&] { checkRecording(recording); });
    failures += report("no file", [] { checkFailure("", "Select a valid IQ recording"); });
    failures += report("broken file", [&] { checkFailure(broken, "Unsupported file format"); });
    _END_();
    sigpath::iqFrontEnd.stop();
    sigpath::sourceManager.unregisterSource("Other");
    gui::uiDispatcher().close();
    return failures ? 1 : 0;
}
