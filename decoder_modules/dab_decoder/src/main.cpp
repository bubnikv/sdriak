#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>

#include <config.h>
#include <core.h>
#include <dsp/multirate/rational_resampler.h>
#include <dsp/processor.h>
#include <gui/gui.h>
#include <gui/widgets/image.h>
#include <imgui/stb_image.h>
#include <module.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>

#include "receiver.h"

SDRPP_MOD_INFO{
    /* Name:          */ "dab_decoder",
    /* Description:   */ "DAB/DAB+ broadcast audio decoder",
    /* Author:        */ "William Yang (DAB-Radio), SDRIAK contributors",
    /* Version:       */ 0, 3, 0,
    /* Max instances: */ -1
};

ConfigManager config;

namespace {
    // The DAB channel raster. The VFO filter is flat across the 1.536 MHz
    // ensemble with room for tuning error and still rejects the neighbour.
    constexpr double kChannelBandwidth = 1712000.0;
    constexpr int kDefaultAudioRate = 48000;

    std::string ensembleKey(uint16_t ensembleId) {
        char key[8];
        std::snprintf(key, sizeof(key), "%04X", unsigned(ensembleId));
        return key;
    }

    // The service the user last chose on each ensemble.
    class ServiceMemory {
    public:
        explicit ServiceMemory(std::map<uint16_t, uint32_t> services) : m_services(std::move(services)) {}

        uint32_t get(uint16_t ensembleId) const {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto found = m_services.find(ensembleId);
            return found == m_services.end() ? 0 : found->second;
        }

        bool set(uint16_t ensembleId, uint32_t serviceId) {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto& stored = m_services[ensembleId];
            const bool changed = stored != serviceId;
            stored = serviceId;
            return changed;
        }

    private:
        mutable std::mutex m_mutex;
        std::map<uint16_t, uint32_t> m_services;
    };

    class DabProcessor : public dsp::Processor<dsp::complex_t, dsp::stereo_t> {
        using Base = dsp::Processor<dsp::complex_t, dsp::stereo_t>;

    public:
        DabProcessor(dsp::stream<dsp::complex_t>* input, std::shared_ptr<ServiceMemory> memory)
            : m_memory(std::move(memory)),
              m_receiver(makeReceiver()),
              m_resampler(kDefaultAudioRate, kDefaultAudioRate, kAudioBlock) {
            init(input);
        }

        ~DabProcessor() override { stop(); }

        void requestReset() { ++m_resetRequested; }
        void setOutputRate(float rate) { m_outputRate.store(rate); }

        dab::Reception reception() const {
            if (m_resetRequested.load() != m_resetCompleted.load()) { return {}; }
            return std::atomic_load(&m_receiver)->reception();
        }

        void select(uint32_t serviceId) {
            if (m_resetRequested.load() == m_resetCompleted.load()) {
                std::atomic_load(&m_receiver)->select(serviceId);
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
        static constexpr int kIqBlock = 16384;
        static constexpr int kAudioBlock = 1024;

        std::shared_ptr<dab::Receiver> makeReceiver() const {
            return std::make_shared<dab::Receiver>([memory = m_memory](uint16_t ensembleId) {
                return memory->get(ensembleId);
            });
        }

        void doStart() override {
            m_stopping.store(false);
            Base::doStart();
        }

        void doStop() override {
            m_stopping.store(true);
            Base::doStop();
        }

        bool processIQ(const dsp::complex_t* samples, int count) {
            for (int offset = 0; offset < count; offset += kIqBlock) {
                if (m_stopping.load()) { return false; }
                const auto pendingReset = m_resetRequested.load();
                if (pendingReset != m_resetCompleted.load()) {
                    std::atomic_store(&m_receiver, makeReceiver());
                    m_resamplerInputRate = 0;
                    m_resetCompleted.store(pendingReset);
                }
                const auto active = std::atomic_load(&m_receiver);
                const int size = std::min(count - offset, kIqBlock);
                for (int i = 0; i < size; ++i) {
                    const auto& sample = samples[offset + i];
                    m_iq[i] = {sample.re, sample.im};
                }
                active->process(m_iq.data(), size);
                if (!writeAudio(*active)) { return false; }
            }
            return true;
        }

        bool writeAudio(dab::Receiver& active) {
            while (!m_stopping.load() && m_resetRequested.load() == m_resetCompleted.load()) {
                const auto block = active.readAudio(m_audio.data(), kAudioBlock);
                if (!block.frames) { return true; }
                const float rate = m_outputRate.load();
                if (block.sampleRate != m_resamplerInputRate || rate != m_resamplerOutputRate ||
                    block.generation != m_audioGeneration) {
                    m_resampler.setRates(block.sampleRate, rate);
                    m_resamplerInputRate = block.sampleRate;
                    m_resamplerOutputRate = rate;
                    m_audioGeneration = block.generation;
                }
                if (m_resampler.maxOutputBuffer() > out.capacity()) {
                    throw std::runtime_error("DAB audio resampler exceeds stream capacity");
                }
                const int frames = m_resampler.process(block.frames, m_audio.data(), out.writeBuf);
                if (frames && !out.swap(frames)) { return false; }
            }
            return !m_stopping.load();
        }

        const std::shared_ptr<ServiceMemory> m_memory;
        std::shared_ptr<dab::Receiver> m_receiver;
        std::atomic<unsigned> m_resetRequested{0};
        std::atomic<unsigned> m_resetCompleted{0};
        std::atomic<bool> m_stopping{false};
        std::atomic<float> m_outputRate{kDefaultAudioRate};
        int m_resamplerInputRate = 0;
        float m_resamplerOutputRate = 0;
        unsigned m_audioGeneration = 0;
        dsp::multirate::RationalResampler<dsp::stereo_t> m_resampler;
        std::array<std::complex<float>, kIqBlock> m_iq;
        std::array<dsp::stereo_t, kAudioBlock> m_audio;
    };

    // Decodes the slideshow image of the playing service into a texture.
    class SlideView {
    public:
        void draw(const dab::Slide& slide) {
            if (slide.image != m_image) {
                m_image = slide.image;
                m_display.reset();
                if (m_image) { decode(*m_image); }
            }
            if (!m_display) { return; }
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            m_display->draw();
            if (!slide.name.empty() && ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", slide.name.c_str()); }
        }

    private:
        // Slideshows are usually 320x240 to 800x800. The budget, 8 MB of RGBA,
        // bounds what a malformed or hostile header makes the decoder allocate.
        static constexpr int kMaxSlideSide = 2048;
        static constexpr long long kMaxSlidePixels = 2048LL * 1024;

        struct StbiFree {
            void operator()(stbi_uc* pixels) const { stbi_image_free(pixels); }
        };

        static bool fits(int width, int height) {
            return width > 0 && height > 0 && width <= kMaxSlideSide && height <= kMaxSlideSide &&
                   (long long)width * height <= kMaxSlidePixels;
        }

        void decode(const std::vector<uint8_t>& data) {
            if (data.empty() || data.size() > size_t(std::numeric_limits<int>::max())) { return; }
            const auto* bytes = data.data();
            const int size = int(data.size());
            int width = 0, height = 0, channels = 0;
            if (!stbi_info_from_memory(bytes, size, &width, &height, &channels)) { return; }
            if (!fits(width, height)) { return; }
            std::unique_ptr<stbi_uc, StbiFree> pixels(stbi_load_from_memory(bytes, size, &width, &height, &channels, 4));
            if (!pixels) { return; }
            // stbi_info and the decoder read the same header; copy only what
            // was checked.
            if (!fits(width, height)) { return; }
            m_display = std::make_unique<ImGui::ImageDisplay>(width, height);
            std::memcpy(m_display->buffer, pixels.get(), size_t(width) * size_t(height) * 4);
            m_display->swap();
        }

        std::shared_ptr<const std::vector<uint8_t>> m_image;
        std::unique_ptr<ImGui::ImageDisplay> m_display;
    };

    class DabDecoderModule : public ModuleManager::Instance {
    public:
        explicit DabDecoderModule(std::string name) : m_name(std::move(name)), m_memory(loadMemory(m_name)) {
            gui::menu.registerEntry(m_name, [](void* ctx) {
                static_cast<DabDecoderModule*>(ctx)->drawMenu();
            }, this, this);
            gui::waterfall.onFFTRedraw.bindHandler(&m_redraw);
            sources::playbackSession().onPlayingChanged.bindHandler(&m_playChanged);
            // Started in postInit(), not here: the module manager disables an
            // instance configured as disabled right after constructing it, and
            // starting here would build the VFO, the stream and the decoding
            // threads only to tear them down again.
        }

        ~DabDecoderModule() override {
            sources::playbackSession().onPlayingChanged.unbindHandler(&m_playChanged);
            gui::waterfall.onFFTRedraw.unbindHandler(&m_redraw);
            gui::menu.removeEntry(m_name);
            disable();
        }

        // Runs after the module manager applied the configured enabled state.
        void postInit() override {
            if (m_startOnPostInit) { enable(); }
        }
        bool isEnabled() override { return m_processor != nullptr; }

        void enable() override {
            if (m_processor) { return; }
            try {
                m_vfo = sigpath::vfoManager.createVFO(m_name, ImGui::WaterfallVFO::REF_CENTER, 0,
                                                      kChannelBandwidth, dab::SAMPLE_RATE,
                                                      kChannelBandwidth, kChannelBandwidth, true);
                if (!m_vfo) { throw std::runtime_error("Could not create the DAB VFO"); }
                m_vfo->setSnapInterval(1000);
                m_availableBandwidth = 0;
                m_lastInBandOffset = m_vfo->tuning.state().centerOffset;
                m_tunedFrequency = frequency();
                m_processor = std::make_unique<DabProcessor>(m_vfo->output, m_memory);
                m_sink = std::make_unique<SinkManager::Stream>(&m_processor->out, &m_rateChanged, kDefaultAudioRate);
                sigpath::sinkManager.registerStream(m_name, m_sink.get());
                m_sinkRegistered = true;
                m_sink->start();
                m_processor->start();
                m_error.clear();
            }
            catch (const std::exception& e) {
                disable();
                m_error = e.what();
                flog::error("Could not start DAB decoder '{}': {}", m_name, m_error);
            }
        }

        void disable() override {
            m_startOnPostInit = false;
            if (m_processor) { m_processor->stop(); }
            if (m_sinkRegistered) {
                sigpath::sinkManager.unregisterStream(m_name);
                m_sinkRegistered = false;
            }
            m_sink.reset();
            m_processor.reset();
            if (m_vfo) {
                sigpath::vfoManager.deleteVFO(m_vfo);
                m_vfo = nullptr;
            }
        }

    private:
        static std::shared_ptr<ServiceMemory> loadMemory(const std::string& name) {
            std::map<uint16_t, uint32_t> services;
            auto access = config.read();
            const json* stored = access.section(name, "services").peek();
            if (stored && stored->is_object()) {
                for (const auto& [key, value] : stored->items()) {
                    unsigned long ensembleId = 0;
                    try { ensembleId = std::stoul(key, nullptr, 16); }
                    catch (const std::exception&) { continue; }
                    if (ensembleId == 0 || ensembleId > 0xFFFF || !value.is_number_unsigned()) { continue; }
                    services[uint16_t(ensembleId)] = value.get<uint32_t>();
                }
            }
            return std::make_shared<ServiceMemory>(std::move(services));
        }

        void choose(uint16_t ensembleId, uint32_t serviceId) {
            m_processor->select(serviceId);
            if (ensembleId == 0 || !m_memory->set(ensembleId, serviceId)) { return; }
            auto access = config.edit();
            access.section(m_name, "services").set(ensembleKey(ensembleId), serviceId);
        }

        double frequency() const {
            return sigpath::tuningModel.centerFrequency() + m_vfo->tuning.state().centerOffset;
        }

        void checkTuning() {
            if (!m_processor) { return; }
            const double span = gui::waterfall.getBandwidth();
            const double maxOffset = (span - kChannelBandwidth) / 2.0;
            double offset = m_vfo->tuning.state().centerOffset;
            if (span != m_availableBandwidth) {
                m_availableBandwidth = span;
                // A source can start at a provisional rate narrower than DAB.
                // Restore the last usable offset if the waterfall clamped the
                // VFO to an edge while changing the source bandwidth.
                if (maxOffset >= 0 && std::abs(offset) > maxOffset) {
                    offset = std::clamp(m_lastInBandOffset, -maxOffset, maxOffset);
                    m_vfo->setCenterOffset(offset);
                }
            }
            if (std::abs(offset) <= maxOffset) { m_lastInBandOffset = offset; }
            const double current = frequency();
            if (current != m_tunedFrequency) {
                m_tunedFrequency = current;
                m_processor->requestReset();
            }
        }

        static const char* syncText(dab::SyncState state) {
            switch (state) {
            case dab::SyncState::ReadingReference: return "Reading the phase reference";
            case dab::SyncState::CoarseFrequency: return "Correcting the frequency";
            case dab::SyncState::FineTime: return "Aligning symbol timing";
            case dab::SyncState::Locked: return "Locked";
            default: return "Searching for the null symbol";
            }
        }

        static void drawSignal(const dab::Signal& signal) {
            ImGui::TextDisabled("%s, offset %+.0f Hz, level %.3f", syncText(signal.state), signal.frequencyOffsetHz, signal.level);
            if (signal.framesDesynced > 0 && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%d of %d frames lost synchronisation", signal.framesDesynced, signal.framesRead);
            }
        }

        static void drawIndicator(const char* label, bool ok) {
            ImGui::TextColored(ok ? ImVec4(0.35f, 0.85f, 0.35f, 1.0f) : ImVec4(0.95f, 0.35f, 0.30f, 1.0f), "%s", label);
            ImGui::SameLine();
        }

        static void drawAudioStatus(const dab::AudioStatus& audio) {
            if (audio.dabPlus) {
                drawIndicator("FC", audio.firecodeOk);
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Superframe firecode"); }
                drawIndicator("RS", audio.reedSolomonOk);
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Reed-Solomon correction"); }
                drawIndicator("AU", audio.accessUnitsOk);
                if (ImGui::IsItemHovered()) { ImGui::SetTooltip("AAC access units"); }
            }
            drawIndicator(audio.dabPlus ? "AAC" : "MP2", audio.decoderOk);
            if (ImGui::IsItemHovered()) { ImGui::SetTooltip("Audio decoder"); }
            ImGui::TextUnformatted(audio.codec.empty() ? "" : audio.codec.c_str());
        }

        static std::string serviceName(const dab::Service& service) {
            char id[16];
            std::snprintf(id, sizeof(id), "%04X", unsigned(service.id));
            const std::string label = service.label.empty() ? std::string("Service ") + id : service.label;
            return label + (service.dabPlus ? " (DAB+)" : " (DAB)");
        }

        void drawMenu() {
            if (!m_error.empty()) {
                ImGui::TextWrapped("%s", m_error.c_str());
                return;
            }
            if (!m_processor) { return; }
            if (!sources::playbackSession().isPlaying()) {
                ImGui::TextUnformatted("Start the source to receive DAB.");
                return;
            }
            if (gui::waterfall.getBandwidth() < kChannelBandwidth) {
                ImGui::TextUnformatted("DAB needs at least 1.712 MHz of source bandwidth.");
                return;
            }
            const auto reception = m_processor->reception();
            if (std::chrono::steady_clock::now() - reception.lastFrame > std::chrono::seconds(1) ||
                reception.services.empty()) {
                ImGui::TextUnformatted("Searching for a DAB ensemble...");
                drawSignal(reception.signal);
                return;
            }

            ImGui::PushID(m_name.c_str());
            ImGui::TextUnformatted(reception.ensemble.empty() ? "DAB ensemble" : reception.ensemble.c_str());
            if (!reception.time.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", reception.time.c_str());
            }
            const auto selected = std::find_if(reception.services.begin(), reception.services.end(), [&](const auto& service) {
                return service.id == reception.selected;
            });
            ImGui::SetNextItemWidth(-1);
            const std::string preview = selected == reception.services.end() ? "Choose an audio service" : serviceName(*selected);
            if (ImGui::BeginCombo("##services", preview.c_str())) {
                for (const auto& service : reception.services) {
                    ImGui::PushID(int(service.id));
                    const std::string label = serviceName(service);
                    if (ImGui::Selectable(label.c_str(), service.id == reception.selected)) {
                        choose(reception.ensembleId, service.id);
                    }
                    if (service.bitrateKbps > 0) {
                        char rate[16];
                        std::snprintf(rate, sizeof(rate), "%d kb/s", service.bitrateKbps);
                        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - ImGui::CalcTextSize(rate).x);
                        ImGui::TextDisabled("%s", rate);
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            if (selected != reception.services.end() && selected->bitrateKbps > 0) {
                ImGui::TextDisabled("%d kb/s, %s", selected->bitrateKbps, selected->protection.c_str());
            }
            drawAudioStatus(reception.audio);
            if (!reception.dynamicLabel.empty()) {
                ImGui::TextWrapped("%s", reception.dynamicLabel.c_str());
            }
            m_slide.draw(reception.slide);
            drawSignal(reception.signal);
            ImGui::PopID();
        }

        const std::string m_name;
        const std::shared_ptr<ServiceMemory> m_memory;
        std::string m_error;
        double m_tunedFrequency = 0;
        double m_availableBandwidth = 0;
        double m_lastInBandOffset = 0;
        bool m_sinkRegistered = false;
        VFOManager::VFO* m_vfo = nullptr;
        std::unique_ptr<DabProcessor> m_processor;
        std::unique_ptr<SinkManager::Stream> m_sink;
        // Cleared by disable(), so an instance disabled before postInit()
        // never starts.
        bool m_startOnPostInit = true;
        SlideView m_slide;
        EventHandler<float> m_rateChanged{[](float rate, void* ctx) {
            static_cast<DabDecoderModule*>(ctx)->m_processor->setOutputRate(rate);
        }, this};
        EventHandler<bool> m_playChanged{[](bool, void* ctx) {
            auto& module = *static_cast<DabDecoderModule*>(ctx);
            if (module.m_processor) { module.m_processor->requestReset(); }
        }, this};
        EventHandler<ImGui::WaterFall::FFTRedrawArgs> m_redraw{[](ImGui::WaterFall::FFTRedrawArgs, void* ctx) {
            static_cast<DabDecoderModule*>(ctx)->checkTuning();
        }, this};
    };
}

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/dab_decoder_config.json");
    config.load(json::object());
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) { return new DabDecoderModule(std::move(name)); }
MOD_EXPORT void _DELETE_INSTANCE_(void* instance) { delete static_cast<DabDecoderModule*>(instance); }
MOD_EXPORT void _END_() { config.shutdown(); }
