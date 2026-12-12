#include "receiver.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>

#include "basic_radio/basic_audio_channel.h"
#include "basic_radio/basic_radio.h"
#include "dab/database/dab_database.h"
#include "ofdm/dab_mapper_ref.h"
#include "ofdm/dab_ofdm_params_ref.h"
#include "ofdm/dab_prs_ref.h"
#include "ofdm/ofdm_demodulator.h"

namespace dab {
    static std::string trimLabel(const std::string& label) {
        const auto last = label.find_last_not_of(' ');
        return last == std::string::npos ? std::string{} : label.substr(0, last + 1);
    }

    struct Receiver::Impl {
        Impl() {
            radio.On_Audio_Channel().Attach([this](subchannel_id_t id, Basic_Audio_Channel& channel) {
                channel.OnAudioData().Attach([this, id](BasicAudioParams format, tcb::span<const uint8_t> bytes) {
                    receiveAudio(id, format, bytes);
                });
                channel.OnDynamicLabel().Attach([this, id](std::string_view label) {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (status.selected == id) { status.dynamicLabel = label; }
                });
            });

            const auto params = get_DAB_OFDM_params(1);
            std::vector<std::complex<float>> reference(params.nb_fft);
            std::vector<int> carriers(params.nb_data_carriers);
            get_DAB_PRS_reference(1, reference);
            get_DAB_mapper_ref(carriers, params.nb_fft);
            demodulator = std::make_unique<OFDM_Demod>(params, reference, carriers, 1);
            demodulator->On_OFDM_Frame().Attach([this](tcb::span<const viterbi_bit_t> bits) {
                decodeFrame(bits);
            });
        }

        void receiveAudio(int subchannel, BasicAudioParams format, tcb::span<const uint8_t> bytes) {
            if (format.bytes_per_sample != sizeof(int16_t) || format.frequency == 0) { return; }
            const size_t channels = format.is_stereo ? 2 : 1;
            const size_t stride = sizeof(int16_t) * channels;
            const size_t frameCount = bytes.size() / stride;

            std::lock_guard<std::mutex> lock(mutex);
            if (status.selected != subchannel) { return; }
            if (sampleRate != format.frequency) {
                sampleRate = format.frequency;
                audio.clear();
                ++audioGeneration;
            }
            // Bound latency when the sink cannot keep up. Keep the latest
            // half second so there is no growing backlog after a stall.
            const size_t maxFrames = sampleRate / 2;
            const size_t firstFrame = frameCount > maxFrames ? frameCount - maxFrames : 0;
            const size_t incoming = frameCount - firstFrame;
            if (audio.size() + incoming > maxFrames) {
                audio.erase(audio.begin(), audio.begin() + (audio.size() + incoming - maxFrames));
            }
            for (size_t i = firstFrame; i < frameCount; ++i) {
                int16_t pcm[2];
                std::memcpy(pcm, bytes.data() + i * stride, stride);
                if (!format.is_stereo) { pcm[1] = pcm[0]; }
                audio.push_back({pcm[0] / 32768.0f, pcm[1] / 32768.0f});
            }
        }

        void decodeFrame(tcb::span<const viterbi_bit_t> bits) {
            // BasicRadio completes all audio callbacks before Process returns.
            // This coordinator owns channel controls and the ensemble database.
            radio.Process(bits);
            const auto& database = radio.GetDatabase();
            std::vector<Service> services;
            for (const auto& component : database.service_components) {
                if (!component.is_complete || component.transport_mode != TransportMode::STREAM_MODE_AUDIO) { continue; }
                if (!radio.Get_Audio_Channel(component.subchannel_id)) { continue; }
                const auto serviceId = component.service_id.get_unique_identifier();
                const auto service = std::find_if(database.services.begin(), database.services.end(), [&](const auto& entry) {
                    return entry.id.get_unique_identifier() == serviceId;
                });
                services.push_back({component.subchannel_id,
                                    service == database.services.end() ? std::string{} : trimLabel(service->label),
                                    component.audio_service_type == AudioServiceType::DAB_PLUS});
            }
            std::sort(services.begin(), services.end(), [](const Service& lhs, const Service& rhs) {
                return lhs.subchannel < rhs.subchannel;
            });

            const int desired = requestedService.load();
            std::lock_guard<std::mutex> lock(mutex);
            int next = desired >= 0 ? desired : status.selected;
            if (next < 0 && !services.empty()) { next = services.front().subchannel; }
            if (next >= 0 && next != status.selected) {
                if (auto* channel = radio.Get_Audio_Channel(static_cast<subchannel_id_t>(next))) {
                    if (status.selected >= 0) {
                        if (auto* previous = radio.Get_Audio_Channel(static_cast<subchannel_id_t>(status.selected))) {
                            previous->GetControls().StopAll();
                        }
                    }
                    channel->GetControls().RunAll();
                    status.selected = next;
                    status.dynamicLabel.clear();
                    audio.clear();
                    ++audioGeneration;
                }
            }
            status.ensemble = trimLabel(database.ensemble.label);
            status.services = std::move(services);
            status.lastFrame = std::chrono::steady_clock::now();
        }

        mutable std::mutex mutex;
        std::atomic<int> requestedService{-1};
        Reception status;
        std::deque<dsp::stereo_t> audio;
        unsigned sampleRate = 48000;
        unsigned audioGeneration = 0;

        // Destroy the demodulator and join its callbacks before releasing radio
        // or the state the callbacks use.
        BasicRadio radio{get_dab_parameters(1), 1};
        std::unique_ptr<OFDM_Demod> demodulator;
    };

    Receiver::Receiver() : impl(std::make_unique<Impl>()) {}
    Receiver::~Receiver() = default;

    void Receiver::process(const std::complex<float>* iq, std::size_t count) {
        impl->demodulator->Process({iq, count});
    }

    void Receiver::select(int subchannel) {
        impl->requestedService.store(subchannel);
    }

    Reception Receiver::reception() const {
        std::lock_guard<std::mutex> lock(impl->mutex);
        return impl->status;
    }

    Audio Receiver::readAudio(dsp::stereo_t* output, int capacity) {
        std::lock_guard<std::mutex> lock(impl->mutex);
        const int count = std::min(capacity, static_cast<int>(impl->audio.size()));
        std::copy_n(impl->audio.begin(), count, output);
        impl->audio.erase(impl->audio.begin(), impl->audio.begin() + count);
        return {count, static_cast<int>(impl->sampleRate), impl->audioGeneration};
    }
}
