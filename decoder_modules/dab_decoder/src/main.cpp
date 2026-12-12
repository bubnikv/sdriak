#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <stdexcept>

#include <dsp/multirate/rational_resampler.h>
#include <dsp/processor.h>
#include <gui/gui.h>
#include <module.h>
#include <signal_path/signal_path.h>

#include "receiver.h"

SDRPP_MOD_INFO{
    /* Name:          */ "dab_decoder",
    /* Description:   */ "DAB/DAB+ broadcast audio decoder",
    /* Author:        */ "SDRIAK contributors",
    /* Version:       */ 0, 2, 0,
    /* Max instances: */ -1
};

namespace {
    constexpr double CHANNEL_BANDWIDTH = 1600000.0;
    constexpr int DEFAULT_AUDIO_RATE = 48000;

    class DabProcessor : public dsp::Processor<dsp::complex_t, dsp::stereo_t> {
        using Base = dsp::Processor<dsp::complex_t, dsp::stereo_t>;

    public:
        explicit DabProcessor(dsp::stream<dsp::complex_t>* input)
            : receiver(std::make_shared<dab::Receiver>()),
              resampler(DEFAULT_AUDIO_RATE, DEFAULT_AUDIO_RATE, AUDIO_BLOCK) {
            init(input);
        }

        ~DabProcessor() override { stop(); }

        void requestReset() { ++resetRequested; }
        void setOutputRate(float rate) { outputRate.store(rate); }

        dab::Reception reception() const {
            if (resetRequested.load() != resetCompleted.load()) { return {}; }
            return std::atomic_load(&receiver)->reception();
        }

        void select(int subchannel) {
            if (resetRequested.load() == resetCompleted.load()) {
                std::atomic_load(&receiver)->select(subchannel);
            }
        }

        int run() override {
            const int count = _in->read();
            if (count < 0) { return -1; }
            try {
                const bool keepRunning = processIQ(_in->readBuf, count);
                _in->flush();
                return keepRunning ? count : -1;
            }
            catch (const std::exception& e) {
                _in->flush();
                flog::error("DAB decoder: {}", e.what());
                return -1;
            }
        }

    private:
        static constexpr int IQ_BLOCK = 16384;
        static constexpr int AUDIO_BLOCK = 1024;

        void doStart() override {
            stopping.store(false);
            Base::doStart();
        }

        void doStop() override {
            stopping.store(true);
            Base::doStop();
        }

        bool processIQ(const dsp::complex_t* samples, int count) {
            for (int offset = 0; offset < count; offset += IQ_BLOCK) {
                if (stopping.load()) { return false; }
                const auto pendingReset = resetRequested.load();
                if (pendingReset != resetCompleted.load()) {
                    std::atomic_store(&receiver, std::make_shared<dab::Receiver>());
                    resamplerInputRate = 0;
                    resetCompleted.store(pendingReset);
                }
                const auto active = std::atomic_load(&receiver);
                const int size = std::min(count - offset, IQ_BLOCK);
                for (int i = 0; i < size; ++i) {
                    const auto& sample = samples[offset + i];
                    iq[i] = {sample.re, sample.im};
                }
                active->process(iq.data(), size);
                if (!writeAudio(*active)) { return false; }
            }
            return true;
        }

        bool writeAudio(dab::Receiver& active) {
            while (!stopping.load() && resetRequested.load() == resetCompleted.load()) {
                const auto block = active.readAudio(audio.data(), AUDIO_BLOCK);
                if (!block.frames) { return true; }
                const float rate = outputRate.load();
                if (block.sampleRate != resamplerInputRate || rate != resamplerOutputRate ||
                    block.generation != audioGeneration) {
                    resampler.setRates(block.sampleRate, rate);
                    resamplerInputRate = block.sampleRate;
                    resamplerOutputRate = rate;
                    audioGeneration = block.generation;
                }
                if (resampler.maxOutputBuffer() > out.capacity()) {
                    throw std::runtime_error("DAB audio resampler exceeds stream capacity");
                }
                const int frames = resampler.process(block.frames, audio.data(), out.writeBuf);
                if (frames && !out.swap(frames)) { return false; }
            }
            return !stopping.load();
        }

        std::shared_ptr<dab::Receiver> receiver;
        std::atomic<unsigned> resetRequested{0};
        std::atomic<unsigned> resetCompleted{0};
        std::atomic<bool> stopping{false};
        std::atomic<float> outputRate{DEFAULT_AUDIO_RATE};
        int resamplerInputRate = 0;
        float resamplerOutputRate = 0;
        unsigned audioGeneration = 0;
        dsp::multirate::RationalResampler<dsp::stereo_t> resampler;
        std::array<std::complex<float>, IQ_BLOCK> iq;
        std::array<dsp::stereo_t, AUDIO_BLOCK> audio;
    };

    class DabDecoderModule : public ModuleManager::Instance {
    public:
        explicit DabDecoderModule(std::string name) : name(std::move(name)) {
            gui::menu.registerEntry(this->name, [](void* ctx) {
                static_cast<DabDecoderModule*>(ctx)->drawMenu();
            }, this, this);
            gui::waterfall.onFFTRedraw.bindHandler(&redraw);
            gui::mainWindow.onPlayStateChange.bindHandler(&playChanged);
            enable();
        }

        ~DabDecoderModule() override {
            gui::mainWindow.onPlayStateChange.unbindHandler(&playChanged);
            gui::waterfall.onFFTRedraw.unbindHandler(&redraw);
            gui::menu.removeEntry(name);
            disable();
        }

        void postInit() override {}
        bool isEnabled() override { return processor != nullptr; }

        void enable() override {
            if (processor) { return; }
            try {
                vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, 0,
                                                    CHANNEL_BANDWIDTH, dab::SAMPLE_RATE,
                                                    CHANNEL_BANDWIDTH, CHANNEL_BANDWIDTH, true);
                if (!vfo) { throw std::runtime_error("Could not create the DAB VFO"); }
                vfo->setSnapInterval(1000);
                availableBandwidth = 0;
                lastInBandOffset = vfo->wtfVFO->centerOffset;
                tunedFrequency = frequency();
                processor = std::make_unique<DabProcessor>(vfo->output);
                sink = std::make_unique<SinkManager::Stream>(&processor->out, &rateChanged, DEFAULT_AUDIO_RATE);
                sigpath::sinkManager.registerStream(name, sink.get());
                sinkRegistered = true;
                sink->start();
                processor->start();
                error.clear();
            }
            catch (const std::exception& e) {
                disable();
                error = e.what();
                flog::error("Could not start DAB decoder '{}': {}", name, error);
            }
        }

        void disable() override {
            if (processor) { processor->stop(); }
            if (sinkRegistered) {
                sigpath::sinkManager.unregisterStream(name);
                sinkRegistered = false;
            }
            sink.reset();
            processor.reset();
            if (vfo) {
                sigpath::vfoManager.deleteVFO(vfo);
                vfo = nullptr;
            }
        }

    private:
        double frequency() const {
            return gui::waterfall.getCenterFrequency() + vfo->wtfVFO->centerOffset;
        }

        void checkTuning() {
            if (!processor) { return; }
            const double span = gui::waterfall.getBandwidth();
            const double maxOffset = (span - CHANNEL_BANDWIDTH) / 2.0;
            double offset = vfo->wtfVFO->centerOffset;
            if (span != availableBandwidth) {
                availableBandwidth = span;
                // A source can start at a provisional rate narrower than DAB.
                // Restore the last usable offset if the waterfall clamped the
                // VFO to an edge while changing the source bandwidth.
                if (maxOffset >= 0 && std::abs(offset) > maxOffset) {
                    offset = std::clamp(lastInBandOffset, -maxOffset, maxOffset);
                    vfo->setCenterOffset(offset);
                }
            }
            if (std::abs(offset) <= maxOffset) { lastInBandOffset = offset; }
            const double current = frequency();
            if (current != tunedFrequency) {
                tunedFrequency = current;
                processor->requestReset();
            }
        }

        void drawMenu() {
            if (!error.empty()) {
                ImGui::TextWrapped("%s", error.c_str());
                return;
            }
            if (!processor) { return; }
            if (!gui::mainWindow.isPlaying()) {
                ImGui::TextUnformatted("Start the source to receive DAB.");
                return;
            }
            if (gui::waterfall.getBandwidth() < CHANNEL_BANDWIDTH) {
                ImGui::TextUnformatted("DAB needs at least 1.6 MHz of source bandwidth.");
                return;
            }
            const auto reception = processor->reception();
            if (std::chrono::steady_clock::now() - reception.lastFrame > std::chrono::seconds(1) ||
                reception.services.empty()) {
                ImGui::TextUnformatted("Searching for a DAB ensemble...");
                return;
            }

            ImGui::TextUnformatted(reception.ensemble.empty() ? "DAB ensemble" : reception.ensemble.c_str());
            const auto selected = std::find_if(reception.services.begin(), reception.services.end(), [&](const auto& service) {
                return service.subchannel == reception.selected;
            });
            ImGui::PushID(name.c_str());
            ImGui::SetNextItemWidth(-1);
            const std::string preview = selected == reception.services.end() ? "Choose an audio service" : serviceName(*selected);
            if (ImGui::BeginCombo("##services", preview.c_str())) {
                for (const auto& service : reception.services) {
                    ImGui::PushID(service.subchannel);
                    const std::string label = serviceName(service);
                    if (ImGui::Selectable(label.c_str(), service.subchannel == reception.selected)) {
                        processor->select(service.subchannel);
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            if (!reception.dynamicLabel.empty()) {
                ImGui::TextWrapped("%s", reception.dynamicLabel.c_str());
            }
            ImGui::PopID();
        }

        static std::string serviceName(const dab::Service& service) {
            const std::string label = service.label.empty() ? "Service " + std::to_string(service.subchannel) : service.label;
            return label + (service.dabPlus ? " (DAB+)" : " (DAB)");
        }

        const std::string name;
        std::string error;
        double tunedFrequency = 0;
        double availableBandwidth = 0;
        double lastInBandOffset = 0;
        bool sinkRegistered = false;
        VFOManager::VFO* vfo = nullptr;
        std::unique_ptr<DabProcessor> processor;
        std::unique_ptr<SinkManager::Stream> sink;
        EventHandler<float> rateChanged{[](float rate, void* ctx) {
            static_cast<DabDecoderModule*>(ctx)->processor->setOutputRate(rate);
        }, this};
        EventHandler<bool> playChanged{[](bool, void* ctx) {
            auto& module = *static_cast<DabDecoderModule*>(ctx);
            if (module.processor) { module.processor->requestReset(); }
        }, this};
        EventHandler<ImGui::WaterFall::FFTRedrawArgs> redraw{[](ImGui::WaterFall::FFTRedrawArgs, void* ctx) {
            static_cast<DabDecoderModule*>(ctx)->checkTuning();
        }, this};
    };
}

MOD_EXPORT void _INIT_() {}
MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) { return new DabDecoderModule(std::move(name)); }
MOD_EXPORT void _DELETE_INSTANCE_(void* instance) { delete static_cast<DabDecoderModule*>(instance); }
MOD_EXPORT void _END_() {}
