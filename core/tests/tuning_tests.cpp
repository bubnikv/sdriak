// Who ends up where when something tunes: the display's centre frequency, the
// VFOs, the frequency selector and the source must agree. No window.
#include "test_support.h"

#include <core.h>
#include <gui/gui.h>
#include <gui/tuner.h>
#include <gui/tuning_display.h>
#include <signal_path/signal_path.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
    using test_support::expect;
    using ImGui::WaterfallVFO;

    constexpr double kSpan = 100e3;
    constexpr double kCentre = 7e6;

    void equal(double value, double wanted, const std::string& what) {
        if (!(std::fabs(value - wanted) <= 1e-3)) { // also NaN
            throw std::runtime_error(what + ": " + std::to_string(value) + ", expected " + std::to_string(wanted));
        }
    }

    // The selected source. Records what it was tuned to.
    struct Source {
        std::vector<double> tuned;
        dsp::stream<dsp::complex_t> stream;
        SourceManager::SourceHandler handler{};

        Source() {
            handler.stream = &stream;
            handler.ctx = this;
            handler.menuHandler = handler.selectHandler = handler.deselectHandler = [](void*) {};
            handler.startHandler = handler.stopHandler = [](void*) {};
            handler.tuneHandler = [](double freq, void* ctx) { static_cast<Source*>(ctx)->tuned.push_back(freq); };
        }

        void expectTuned(std::initializer_list<double> wanted, const std::string& what) {
            equal((double)tuned.size(), (double)wanted.size(), what + ", number of source tunes");
            size_t i = 0;
            for (double freq : wanted) { equal(tuned[i++], freq, what + ", source"); }
            tuned.clear();
        }
    };

    Source& source() {
        static Source instance;
        return instance;
    }

    VFOManager::VFO* create(const char* name, int reference = WaterfallVFO::REF_CENTER, double offset = 0.0) {
        auto* vfo = sigpath::vfoManager.createVFO(name, reference, offset, 2000, 2000, 500, 5000, false);
        expect(vfo != nullptr, "could not create a VFO");
        return vfo;
    }

    // The VFOs of one test, on an unzoomed display at kCentre.
    struct Display {
        explicit Display(double view = kSpan) {
            tuner::unlockVFO();
            auto& wtf = gui::waterfall;
            wtf.setBandwidth(kSpan);
            wtf.setViewBandwidth(kSpan);
            wtf.setViewOffset(0);
            wtf.setViewBandwidth(view);
            wtf.setCenterFrequency(kCentre);
            sigpath::tuningModel.selectVfo("");
            wtf.centerFreqMoved = false;
            gui::freqSelect.setFrequency((int64_t)kCentre);
            gui::freqSelect.frequencyChanged = false;
            sigpath::sourceManager.tune(kCentre);
            source().tuned.clear();
        }
        ~Display() {
            tuner::unlockVFO();
            for (auto* vfo : vfos) { sigpath::vfoManager.deleteVFO(vfo); }
        }

        VFOManager::VFO* add(VFOManager::VFO* vfo) {
            vfos.push_back(vfo);
            sigpath::tuningModel.selectVfo(vfo->getName());
            sigpath::tuningModel.takeSelectionChanged();
            return vfo;
        }

        void remove(VFOManager::VFO* vfo) {
            vfos.erase(std::find(vfos.begin(), vfos.end(), vfo));
            sigpath::vfoManager.deleteVFO(vfo);
        }

        std::vector<VFOManager::VFO*> vfos;
    };

    void expectCentre(double wanted, const std::string& what) {
        equal(sigpath::tuningModel.centerFrequency(), wanted, what + ", model's centre");
        equal(gui::waterfall.getCenterFrequency(), wanted, what + ", centre");
    }

    // Mean power that the VFO's DSP lets through from a carrier.
    double received(VFOManager::VFO* vfo, double carrier) {
        constexpr int count = 10000;
        std::vector<dsp::complex_t> in(count), out(count);
        double power = 0.0;
        int samples = 0;
        double phase = 0.0;
        for (int block = 0; block < 3; ++block) {
            for (auto& sample : in) {
                sample = { (float)std::cos(phase), (float)std::sin(phase) };
                phase = std::remainder(phase + 2.0 * 3.14159265358979323846 * carrier / kSpan, 2.0 * 3.14159265358979323846);
            }
            const int n = vfo->dspVFO->process(count, in.data(), out.data());
            if (block < 2) { continue; } // the filters settle
            for (int i = 0; i < n; ++i) { power += out[i].re * out[i].re + out[i].im * out[i].im; }
            samples += n;
        }
        return samples ? power / samples : 0.0;
    }

    void sharedModel() {
        Display display;
        sigpath::tuningModel.setCenterFrequency(7.3e6);
        expectCentre(7.3e6, "set in the model");
        // A panel with a waterfall of its own does not follow the receiver.
        const auto panel = std::make_unique<ImGui::WaterFall>(); // 4 MB
        panel->setCenterFrequency(2500);
        panel->setBandwidth(5000);
        expectCentre(7.3e6, "another waterfall");
        equal(panel->getCenterFrequency(), 2500, "another waterfall, own centre");
        equal(sigpath::tuningModel.span(), kSpan, "another waterfall changed the span");
        equal(panel->getBandwidth(), 5000, "another waterfall, own span");
    }

    void normalTuning() {
        {
            Display display;
            auto* vfo = display.add(create("A"));
            tuner::tune(tuner::TUNER_MODE_NORMAL, "A", kCentre + 10e3);
            equal(vfo->getOffset(), 10e3, "in view, offset");
            expectCentre(kCentre, "in view");
            source().expectTuned({}, "in view");

            // Above the span: the VFO moves to the lower edge, a tenth of the
            // view inside, and the source follows. Below it, the reverse.
            tuner::tune(tuner::TUNER_MODE_NORMAL, "A", 7.2e6);
            equal(vfo->getOffset(), -39e3, "above the span, offset");
            expectCentre(7.239e6, "above the span");
            source().expectTuned({ 7.239e6 }, "above the span");
            tuner::tune(tuner::TUNER_MODE_NORMAL, "A", 7e6);
            equal(vfo->getOffset(), 39e3, "below the span, offset");
            expectCentre(6.961e6, "below the span");
            source().expectTuned({ 6.961e6 }, "below the span");
        }
        {
            // Inside the span and outside a zoomed view: only the view moves.
            Display display(20e3);
            auto* vfo = display.add(create("A"));
            tuner::tune(tuner::TUNER_MODE_NORMAL, "A", kCentre + 20e3);
            equal(vfo->getOffset(), 20e3, "outside the view, offset");
            equal(gui::waterfall.getViewOffset(), 27e3, "outside the view, view");
            expectCentre(kCentre, "outside the view");
            source().expectTuned({}, "outside the view");
        }
        {
            // The tuned frequency is the reference edge, not the middle.
            Display display;
            auto* vfo = display.add(create("USB", WaterfallVFO::REF_LOWER));
            tuner::tune(tuner::TUNER_MODE_NORMAL, "USB", kCentre + 10e3);
            equal(vfo->getOffset(), 10e3, "lower edge, offset");
            equal(vfo->tuning.state().centerOffset, 11e3, "lower edge, middle");
            equal(vfo->tuning.state().lowerOffset, 10e3, "lower edge, lower");
            equal(vfo->tuning.state().upperOffset, 12e3, "lower edge, upper");
        }
        {
            Display display;
            tuner::tune(tuner::TUNER_MODE_NORMAL, "", 7.1e6);
            expectCentre(7.1e6, "without a VFO");
            source().expectTuned({ 7.1e6 }, "without a VFO");
        }
    }

    void centreTuning() {
        Display display(20e3);
        auto* vfo = display.add(create("A", WaterfallVFO::REF_CENTER, 30e3));
        auto* other = display.add(create("B", WaterfallVFO::REF_CENTER, 5e3));
        gui::waterfall.setViewOffset(20e3);
        tuner::tune(tuner::TUNER_MODE_CENTER, "A", 7.05e6);
        equal(vfo->getOffset(), 0, "centre tuning, offset");
        equal(other->getOffset(), 5e3, "centre tuning, other VFO");
        equal(gui::waterfall.getViewOffset(), 0, "centre tuning, view");
        equal((double)gui::freqSelect.frequency, 7.05e6, "centre tuning, selector");
        expectCentre(7.05e6, "centre tuning");
        source().expectTuned({ 7.05e6 }, "centre tuning");

        tuner::tune(tuner::TUNER_MODE_CENTER, "missing", 7.3e6);
        expectCentre(7.05e6, "centre tuning a missing VFO");
        source().expectTuned({}, "centre tuning a missing VFO");
    }

    void iqOnlyTuning() {
        Display display;
        auto* vfo = display.add(create("A", WaterfallVFO::REF_CENTER, 10e3));
        tuner::tune(tuner::TUNER_MODE_IQ_ONLY, "", 7.1e6);
        expectCentre(7.1e6, "IQ only");
        equal(vfo->getOffset(), 10e3, "IQ only, offset");
        // MainWindow then moves the frequency selector and saves the centre.
        expect(gui::waterfall.centerFreqMoved, "IQ only tuning did not report a moved centre");
        source().expectTuned({ 7.1e6 }, "IQ only");

        // As with a dragged scale, the source is left to MainWindow.
        gui::waterfall.centerFreqMoved = false;
        tuner::requestCenter(7.2e6);
        expectCentre(7.2e6, "requested centre");
        equal(vfo->getOffset(), 10e3, "requested centre, offset");
        expect(gui::waterfall.centerFreqMoved, "MainWindow does not hear of the requested centre");
        source().expectTuned({}, "requested centre");
    }

    // The waterfall must have the new size before a line of it arrives.
    void fftSize() {
        std::vector<int> announced;
        EventHandler<int> handler{ [](int size, void* ctx) { static_cast<std::vector<int>*>(ctx)->push_back(size); }, &announced };
        auto& frontEnd = sigpath::iqFrontEnd;
        frontEnd.onFFTRestart.bindHandler(&handler);
        frontEnd.setFFTSize(2048);
        equal(gui::waterfall.getRawFFTSize(), 2048, "FFT size of the waterfall");
        frontEnd.setFFTRate(2);
        frontEnd.setFFTWindow(IQFrontEnd::HANN);
        expect(announced == std::vector<int>{ 2048 }, "a new FFT rate or window clears the display");
        frontEnd.setFFTSize(1024);
        frontEnd.setFFTSize(1024); // clears the display again
        frontEnd.onFFTRestart.unbindHandler(&handler);
        expect(announced == std::vector<int>{ 2048, 1024, 1024 }, "wrong FFT sizes announced");
        equal(gui::waterfall.getRawFFTSize(), 1024, "FFT size of the waterfall");
    }

    // rigctl reads a VFO on its network thread while the user tunes. Whether
    // that is a data race shows under ThreadSanitizer.
    void readFromAnotherThread() {
        Display display;
        auto* vfo = display.add(create("A"));
        std::atomic<bool> reading{false}, quit{false}, wrong{false};
        std::thread reader([&] {
            while (!quit) {
                const double offset = sigpath::vfoManager.getOffset("A");
                const double bandwidth = sigpath::vfoManager.getBandwidth("A");
                const int reference = sigpath::vfoManager.getReference("A");
                if (offset < 0 || offset > 1000 || bandwidth < 2000 || bandwidth > 3000 ||
                    reference < WaterfallVFO::REF_LOWER || reference > WaterfallVFO::REF_UPPER) { wrong = true; }
                reading = true;
            }
        });
        while (!reading) { std::this_thread::yield(); }
        for (int i = 0; i <= 1000; i++) {
            vfo->tuning.setOffset(i);
            vfo->tuning.setBandwidth(2000 + i);
            vfo->tuning.setReference(i % 3);
        }
        quit = true;
        reader.join();
        expect(!wrong, "another thread read a value that was never set");
        // The last value of every way to change them.
        vfo->tuning.setReference(WaterfallVFO::REF_LOWER);
        vfo->tuning.setCenterOffset(5000);
        equal(sigpath::vfoManager.getOffset("A"), 5000 - 1500, "offset for other threads");
        equal(sigpath::vfoManager.getBandwidth("A"), 3000, "bandwidth for other threads");
        equal(sigpath::vfoManager.getReference("A"), WaterfallVFO::REF_LOWER, "reference for other threads");
    }

    // The receive path sends spectra, which measure the selected VFO's level,
    // while the user tunes and changes the FFT hold, and the meter shows it.
    // Races show under ThreadSanitizer.
    void spectrumWhileTuning() {
        Display display;
        display.add(create("A"));
        std::atomic<int> lines{0};
        std::atomic<bool> quit{false};
        const auto push = [](float level) {
            if (float* line = gui::waterfall.getFFTBuffer()) {
                std::fill_n(line, gui::waterfall.getRawFFTSize(), level);
                gui::waterfall.pushFFT();
            }
        };
        std::thread receiver([&] {
            while (!quit) {
                // Every other line has no data, which blanks the meter.
                push(++lines % 2 ? -100.0f : -INFINITY);
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        });
        bool mixed = false;
        for (int i = 0; i < 20 || lines < 20; ++i) {
            tuner::tune(tuner::TUNER_MODE_NORMAL, "A", kCentre + (i % 50) * 1e3);
            auto* vfo = display.add(create("B"));
            vfo->setBandwidth(2000 + i % 1000);
            display.remove(vfo);
            gui::waterfall.setFFTHold(i % 2 == 0);
            gui::waterfall.setFFTHoldSpeed(0.1f * (i % 5));
            const auto signal = gui::waterfall.selectedVFOSignal();
            const bool valid = std::isfinite(signal.level);
            if (std::isfinite(signal.levelMax) != valid || std::isfinite(signal.snr) != valid) { mixed = true; }
            std::this_thread::yield();
        }
        quit = true;
        receiver.join();
        gui::waterfall.setFFTHold(false);
        expect(!mixed, "the meter got values of two spectra");
        push(-100);
        const auto signal = gui::waterfall.selectedVFOSignal();
        equal(signal.level, -100, "level of the selected VFO");
        equal(signal.levelMax, -100, "peak level of the selected VFO");
        equal(signal.snr, 0, "SNR of the selected VFO");
        push(-INFINITY);
        expect(std::isnan(gui::waterfall.selectedVFOSignal().snr), "a spectrum without data kept the SNR");
    }

    // A source moves the centre: OpenWebRX when it takes over another profile.
    void movedCentre() {
        Display display;
        auto* a = display.add(create("A", WaterfallVFO::REF_LOWER, 10e3));
        auto* edge = display.add(create("Edge", WaterfallVFO::REF_CENTER, -40e3));
        const auto expectAt = [&](double centre, double offset, double edgeOffset, const std::string& what) {
            expectCentre(centre, what);
            equal(a->getOffset(), offset, what + ", offset");
            equal(edge->getOffset(), edgeOffset, what + ", offset at the edge");
            source().expectTuned({ centre }, what);
            expect(!gui::waterfall.centerFreqMoved, "the source would be tuned a second time");
        };

        // Both stay on their frequency, except where the span ends.
        tuner::moveCenter(kCentre + 20e3, true);
        expectAt(kCentre + 20e3, -10e3, -49e3, "keeping frequencies");
        tuner::moveCenter(kCentre, true);
        expectAt(kCentre, 10e3, -29e3, "keeping frequencies, back");

        tuner::moveCenter(kCentre + 20e3, false);
        expectAt(kCentre + 20e3, 10e3, -29e3, "keeping offsets");
        // More than the span away.
        tuner::moveCenter(kCentre + 20e3 + kSpan + 1, true);
        expectAt(kCentre + 20e3 + kSpan + 1, 10e3, -29e3, "a jump past the span");
    }

    // As with the QMX, which demodulates 12 kHz above the IQ centre.
    void lockedTuning() {
        for (int mode : { (int)tuner::TUNER_MODE_NORMAL, (int)tuner::TUNER_MODE_CENTER }) {
            Display display(20e3);
            auto* vfo = display.add(create("USB", WaterfallVFO::REF_LOWER));
            expect(tuner::lockVFOtoCenter(12e3), "a new lock is not reported");
            expect(!tuner::lockVFOtoCenter(12e3), "an unchanged lock is reported");
            tuner::tune(mode, "USB", 7.074e6);
            equal(vfo->getOffset(), 12e3, "locked, offset");
            expectCentre(7.062e6, "locked");
            equal((double)gui::freqSelect.frequency, 7.074e6, "locked, selector");
            equal(gui::waterfall.getViewOffset(), 13e3, "locked, view on the middle of the VFO");
            source().expectTuned({ 7.062e6 }, "locked");
        }
    }

    void reportedFrequency() {
        Display display;
        auto* vfo = display.add(create("A", WaterfallVFO::REF_CENTER, 10e3));
        std::vector<double> retunes;
        EventHandler<double> onRetune{
            [](double freq, void* ctx) { static_cast<std::vector<double>*>(ctx)->push_back(freq); }, &retunes
        };
        sigpath::sourceManager.onRetune.bindHandler(&onRetune);

        // The user's input goes first.
        gui::waterfall.centerFreqMoved = true;
        expect(!sigpath::sourceManager.reportCenterFrequency(7.2e6), "a report overtook a dragged scale");
        gui::waterfall.centerFreqMoved = false;
        gui::freqSelect.frequencyChanged = true;
        expect(!sigpath::sourceManager.reportCenterFrequency(7.2e6), "a report overtook the selector");
        gui::freqSelect.frequencyChanged = false;
        expectCentre(kCentre, "refused report");

        expect(sigpath::sourceManager.reportCenterFrequency(7.2e6), "a report was refused");
        expectCentre(7.2e6, "report");
        equal(vfo->getOffset(), 10e3, "report, offset");
        equal((double)gui::freqSelect.frequency, 7.21e6, "report, selector");
        equal(core::configManager.read().value("frequency", 0.0), 7.2e6, "report, saved");
        // The source is there already.
        source().expectTuned({}, "report");
        expect(retunes == std::vector<double>{ 7.2e6 }, "a report did not announce the retune once");
        expect(sigpath::sourceManager.reportCenterFrequency(7.2e6) && retunes.size() == 1, "a repeated report announced a retune");

        // With a converter, the display shows the received frequency.
        sigpath::sourceManager.setTuningOffset(125e6);
        source().expectTuned({ 132.2e6 }, "converter");
        expect(sigpath::sourceManager.reportCenterFrequency(132.3e6), "a report with a converter was refused");
        expectCentre(7.3e6, "report with a converter");
        sigpath::sourceManager.setTuningOffset(0);
        sigpath::sourceManager.onRetune.unbindHandler(&onRetune);
    }

    void changedSpan() {
        Display display(20e3);
        auto* inside = display.add(create("A", WaterfallVFO::REF_CENTER, 5e3));
        auto* above = display.add(create("B", WaterfallVFO::REF_CENTER, 30e3));
        auto* below = display.add(create("C", WaterfallVFO::REF_CENTER, -30e3));
        gui::waterfall.setBandwidth(40e3);
        equal(sigpath::tuningModel.span(), 40e3, "narrower span, model");
        equal(gui::waterfall.getViewBandwidth(), 8e3, "narrower span, view");
        equal(inside->getOffset(), 5e3, "narrower span, VFO inside");
        equal(above->getOffset(), 20e3, "narrower span, VFO above");
        equal(below->getOffset(), -20e3, "narrower span, VFO below");
        expectCentre(kCentre, "narrower span");
        source().expectTuned({}, "narrower span");
    }

    void selection() {
        Display display;
        auto* a = display.add(create("A"));
        auto* b = display.add(create("B"));
        auto* c = display.add(create("C"));
        auto& wtf = gui::waterfall;
        auto& tuning = sigpath::tuningModel;
        display.remove(b);
        expect(tuning.selectedVfo() == "C" && !tuning.takeSelectionChanged(), "deleting another VFO changed the selection");
        display.remove(c);
        expect(tuning.selectedVfo() == "A" && tuning.takeSelectionChanged(), "deleting the selected VFO did not select the first");
        expect(!tuning.takeSelectionChanged(), "a new selection is reported twice");
        expect(wtf.selectedVFO == "A" && &wtf.getSelectedVFO()->tuning == &a->tuning, "the waterfall shows another selection");
        tuning.selectVfo("A");
        expect(!tuning.takeSelectionChanged(), "selecting the selected VFO is reported");
        display.remove(a);
        expect(tuning.selectedVfo().empty() && tuning.takeSelectionChanged(), "deleting the last VFO kept the selection");
        expect(wtf.getSelectedVFO() == nullptr, "a deleted VFO is selected");
    }

    // The waterfall shows the model's VFOs and nothing of a removed one.
    void shownVFOs() {
        Display display;
        auto& shown = gui::waterfall.vfos;
        const auto before = shown.size();
        auto* vfo = display.add(create("A", WaterfallVFO::REF_LOWER, 10e3));
        expect(shown.size() == before + 1 && &shown.at("A")->tuning == &vfo->tuning, "a new VFO is not shown");
        equal(shown.at("A")->upperOffset, 12e3, "shown VFO, upper edge");
        display.remove(vfo);
        expect(shown.size() == before && gui::waterfall.getSelectedVFO() == nullptr, "a removed VFO is still shown");
    }

    // A source names the range of its hardware; the selector works in displayed
    // frequencies.
    void tuningLimits() {
        const auto expectLimits = [](double min, double max, const std::string& what) {
            const auto& limits = sigpath::tuningModel.limits();
            expect(limits.active, "no limits");
            equal((double)limits.min, min, what + ", minimum");
            equal((double)limits.max, max, what + ", maximum");
        };
        sigpath::sourceManager.setTuningLimits(24e6, 1750e6);
        expectLimits(24e6, 1750e6, "limits");
        sigpath::sourceManager.setTuningOffset(125e6); // upconverter
        expectLimits(0, 1625e6, "limits with a converter");
        sigpath::sourceManager.setTuningOffset(0);
        expectLimits(24e6, 1750e6, "limits without the converter");
        sigpath::sourceManager.clearTuningLimits();
        expect(!sigpath::tuningModel.limits().active, "limits are not released");
    }

    // The model alone, without a waterfall and a DSP.
    void modelVFOs() {
        TuningModel model;
        expect(model.findVfo("B") == nullptr, "an empty model has a VFO");
        auto& b = model.addVfo("B");
        model.addVfo("A");
        expect(model.findVfo("B") == &b && model.vfos().size() == 2, "the model lost a VFO");
        expect(model.selectedVfo().empty(), "adding a VFO selected it");
        model.selectVfo("B");
        model.removeVfo("B");
        expect(model.selectedVfo() == "A" && model.findVfo("B") == nullptr, "removing the selected VFO");

        // What a display compares to know that it has to draw again.
        auto& a = *model.findVfo("A");
        uint64_t drawn = a.revision();
        const auto differs = [&] {
            const uint64_t before = std::exchange(drawn, a.revision());
            return before != drawn;
        };
        a.setBandwidth(2000);
        expect(differs(), "a new bandwidth is not drawn");
        a.setBandwidth(2000);
        a.setReference(VfoTuning::REF_CENTER);
        a.setOutOfWindow(false);
        expect(!differs(), "an unchanged VFO is drawn again");
        a.setOffset(500);
        expect(differs(), "a new offset is not drawn");
        a.setOutOfWindow(true);
        expect(differs(), "leaving the IQ window is not drawn");
    }

    // Dragging changes the model's VFO; the frame then hands it to the DSP.
    void draggedVFO() {
        Display display;
        auto* vfo = display.add(create("A"));
        expect(received(vfo, 0) > 0.5 && received(vfo, 20e3) < 0.01, "a new VFO does not receive at its offset");
        vfo->tuning.setCenterOffset(20e3);
        expect(vfo->tuning.offsetChanged(), "a dragged VFO is not marked");
        expect(received(vfo, 20e3) < 0.01, "a drag reached the DSP before the frame");
        sigpath::vfoManager.updateFromWaterfall();
        expect(!vfo->tuning.offsetChanged(), "a dragged VFO stayed marked");
        equal(sigpath::vfoManager.getOffset("A"), 20e3, "dragged, offset");
        expect(received(vfo, 20e3) > 0.5 && received(vfo, 0) < 0.01, "the DSP did not follow a dragged VFO");
        sigpath::vfoManager.setOffset("A", -10e3);
        expect(received(vfo, -10e3) > 0.5, "the DSP did not follow a tuned VFO");
    }

    void bandwidthAndReference() {
        Display display;
        auto* vfo = display.add(create("USB", WaterfallVFO::REF_LOWER, 10e3));
        vfo->getBandwidthChanged();
        vfo->setBandwidth(3000);
        equal(vfo->getOffset(), 10e3, "wider, offset");
        equal(vfo->tuning.state().lowerOffset, 10e3, "wider, lower edge");
        equal(vfo->tuning.state().upperOffset, 13e3, "wider, upper edge");
        equal(sigpath::vfoManager.getBandwidth("USB"), 3000, "wider, bandwidth");
        expect(vfo->getBandwidthChanged() && !vfo->getBandwidthChanged(), "a new bandwidth is not reported once");
        vfo->setReference(WaterfallVFO::REF_UPPER);
        // As from USB to LSB: the tuned frequency stays, the passband moves.
        equal(vfo->getOffset(), 10e3, "upper reference, offset");
        equal(vfo->tuning.state().centerOffset, 8.5e3, "upper reference, middle");
        expect(std::isnan(sigpath::vfoManager.getBandwidth("missing")), "a missing VFO has a bandwidth");
    }
}

int main() {
    return test_support::run("tuning_tests", [] {
        test_support::TemporaryDirectory root("tuning_tests_");
        gui::connectTuningDisplay();
        core::args.define('s', "server", "", false);
        core::configManager.setPath((root.path / "config.json").string());
        core::configManager.load(json::object());
        dsp::stream<dsp::complex_t> noInput;
        sigpath::iqFrontEnd.init(&noInput, kSpan, false, 1, false, 1024, 1, IQFrontEnd::RECTANGULAR,
                                 [](void*) -> float* { return nullptr; }, [](void*) {}, nullptr);
        gui::waterfall.setRawFFTSize(1024);
        sigpath::sourceManager.registerSource("Test", &source().handler);
        sigpath::sourceManager.selectSource("Test");

        sharedModel();
        normalTuning();
        centreTuning();
        iqOnlyTuning();
        readFromAnotherThread();
        spectrumWhileTuning();
        fftSize();
        movedCentre();
        lockedTuning();
        reportedFrequency();
        changedSpan();
        selection();
        shownVFOs();
        tuningLimits();
        modelVFOs();
        draggedVFO();
        bandwidthAndReference();

        sigpath::sourceManager.unregisterSource("Test");
        core::configManager.shutdown();
    });
}
