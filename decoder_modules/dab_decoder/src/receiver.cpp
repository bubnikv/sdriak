#include "receiver.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

#include "basic_radio/basic_audio_channel.h"
#include "basic_radio/basic_dab_channel.h"
#include "basic_radio/basic_dab_plus_channel.h"
#include "basic_radio/basic_radio.h"
#include "basic_radio/basic_slideshow.h"
#include "dab/constants/subchannel_protection_tables.h"
#include "dab/dab_misc_info.h"
#include "dab/database/dab_database.h"
#include "ofdm/dab_mapper_ref.h"
#include "ofdm/dab_ofdm_params_ref.h"
#include "ofdm/dab_prs_ref.h"
#include "ofdm/ofdm_demodulator.h"

namespace dab {
    namespace {
        constexpr int kTransmissionMode = 1;
        // Frames the OFDM engine may queue ahead of the service decoder before
        // it waits. A Mode I frame lasts 96 ms.
        constexpr std::size_t kMaxPendingFrames = 4;

        std::string trimLabel(const std::string& label) {
            const auto last = label.find_last_not_of(' ');
            return last == std::string::npos ? std::string{} : label.substr(0, last + 1);
        }

        // Alphabetical, with services still waiting for their label last.
        bool labelLess(const Service& lhs, const Service& rhs) {
            if (lhs.label.empty() != rhs.label.empty()) { return rhs.label.empty(); }
            const auto lowered = [](const std::string& text) {
                std::string out(text);
                std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                return out;
            };
            const auto left = lowered(lhs.label);
            const auto right = lowered(rhs.label);
            return left != right ? left < right : lhs.id < rhs.id;
        }

        SyncState syncState(OFDM_Demod::State state) {
            switch (state) {
            case OFDM_Demod::State::READING_NULL_AND_PRS: return SyncState::ReadingReference;
            case OFDM_Demod::State::RUNNING_COARSE_FREQ_SYNC: return SyncState::CoarseFrequency;
            case OFDM_Demod::State::RUNNING_FINE_TIME_SYNC: return SyncState::FineTime;
            case OFDM_Demod::State::READING_SYMBOLS: return SyncState::Locked;
            default: return SyncState::Searching;
            }
        }

        std::string sampleRateText(std::size_t hz) {
            return hz % 1000 == 0 ? std::to_string(hz / 1000) + " kHz" : std::to_string(hz) + " Hz";
        }

        AudioStatus audioStatus(Basic_Audio_Channel& channel) {
            AudioStatus status;
            if (channel.GetType() == AudioServiceType::DAB_PLUS) {
                auto& dabPlus = static_cast<Basic_DAB_Plus_Channel&>(channel);
                const auto& header = dabPlus.GetSuperFrameHeader();
                status.dabPlus = true;
                if (header.sampling_rate) {
                    const char* profile = !header.is_spectral_band_replication ? "AAC-LC"
                                          : header.is_parametric_stereo        ? "HE-AAC v2"
                                                                               : "HE-AAC";
                    const bool stereo = header.is_stereo || header.is_parametric_stereo;
                    status.codec = std::string(profile) + ", " + sampleRateText(header.sampling_rate) + (stereo ? ", stereo" : ", mono");
                }
                status.firecodeOk = !dabPlus.IsFirecodeError();
                status.reedSolomonOk = !dabPlus.IsRSError();
                status.accessUnitsOk = !dabPlus.IsAUError();
                status.decoderOk = !dabPlus.IsCodecError();
            }
            else if (channel.GetType() == AudioServiceType::DAB) {
                auto& dab = static_cast<Basic_DAB_Channel&>(channel);
                const auto& params = dab.GetAudioParams();
                if (params) {
                    status.codec = "MP2, " + sampleRateText(params->sample_rate) + (params->is_stereo ? ", stereo, " : ", mono, ") +
                                   std::to_string(params->bitrate_kbps) + " kb/s";
                }
                status.decoderOk = !dab.GetIsError();
            }
            return status;
        }

        std::string formatTime(const DAB_Datetime& time) {
            if (time.year == 0) { return {}; }
            char text[32];
            std::snprintf(text, sizeof(text), "%04d-%02d-%02d %02u:%02u UTC", time.year, time.month, time.day,
                          unsigned(time.hours), unsigned(time.minutes));
            return text;
        }

        Slide toSlide(const std::shared_ptr<Basic_Slideshow>& slideshow) {
            if (!slideshow || slideshow->image_type == Basic_Image_Type::NONE || slideshow->image_data.empty()) { return {}; }
            // The engine never changes a slideshow after publishing it, so the
            // image can be shared without a copy.
            return {slideshow->transport_id, slideshow->name,
                    std::shared_ptr<const std::vector<uint8_t>>(slideshow, &slideshow->image_data)};
        }
    }

    struct Receiver::Impl {
        explicit Impl(ServicePreference preference) : m_preference(std::move(preference)) {
            m_radio.On_Audio_Channel().Attach([this](subchannel_id_t id, Basic_Audio_Channel& channel) {
                channel.OnAudioData().Attach([this, id](BasicAudioParams format, tcb::span<const uint8_t> bytes) {
                    receiveAudio(id, format, bytes);
                });
                channel.OnDynamicLabel().Attach([this, id](std::string_view label) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_activeSubchannel == id) { m_status.dynamicLabel = label; }
                });
                channel.GetSlideshowManager().OnNewSlideshow().Attach([this, id](std::shared_ptr<Basic_Slideshow> slideshow) {
                    auto slide = toSlide(slideshow);
                    if (!slide.image) { return; }
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (m_activeSubchannel == id) { m_status.slide = std::move(slide); }
                });
            });

            const auto params = get_DAB_OFDM_params(kTransmissionMode);
            std::vector<std::complex<float>> reference(params.nb_fft);
            std::vector<int> carriers(params.nb_data_carriers);
            get_DAB_PRS_reference(kTransmissionMode, reference);
            get_DAB_mapper_ref(carriers, params.nb_fft);
            m_demodulator = std::make_unique<OFDM_Demod>(params, reference, carriers, 1);
            m_demodulator->On_OFDM_Frame().Attach([this](tcb::span<const viterbi_bit_t> bits) {
                queueFrame(bits);
            });
            m_radioThread = std::thread([this] { radioLoop(); });
        }

        ~Impl() {
            {
                std::lock_guard<std::mutex> lock(m_frameMutex);
                m_closing = true;
            }
            m_frameCv.notify_all();
            m_radioThread.join();
            // Stop the OFDM threads before the radio and the state their
            // callbacks use go away. Frames that still arrive are dropped.
            m_demodulator.reset();
        }

        void process(const std::complex<float>* iq, std::size_t count) {
            m_demodulator->Process({iq, count});
            // The OFDM coordinator updates these between frames, so a snapshot
            // can mix two frames, as in DAB-Radio's own GUI. They are only shown.
            Signal signal;
            signal.state = syncState(m_demodulator->GetState());
            signal.level = m_demodulator->GetSignalAverage();
            signal.frequencyOffsetHz = m_demodulator->GetNetFrequencyOffset() * float(SAMPLE_RATE);
            signal.framesRead = m_demodulator->GetTotalFramesRead();
            signal.framesDesynced = m_demodulator->GetTotalFramesDesync();
            std::lock_guard<std::mutex> lock(m_mutex);
            m_status.signal = signal;
        }

        // OFDM coordinator thread. Waits while the service decoder is behind,
        // which in turn holds back the IQ producer.
        void queueFrame(tcb::span<const viterbi_bit_t> bits) {
            std::unique_lock<std::mutex> lock(m_frameMutex);
            m_frameCv.wait(lock, [this] { return m_closing || m_frames.size() < kMaxPendingFrames; });
            if (m_closing) { return; }
            std::vector<viterbi_bit_t> frame;
            if (!m_spareFrames.empty()) {
                frame = std::move(m_spareFrames.back());
                m_spareFrames.pop_back();
            }
            frame.assign(bits.begin(), bits.end());
            m_frames.push_back(std::move(frame));
            m_frameCv.notify_all();
        }

        void radioLoop() {
            std::unique_lock<std::mutex> lock(m_frameMutex);
            while (true) {
                m_frameCv.wait(lock, [this] { return m_closing || !m_frames.empty(); });
                if (m_closing) { return; }
                auto frame = std::move(m_frames.front());
                m_frames.pop_front();
                m_frameCv.notify_all();
                lock.unlock();
                decodeFrame(frame);
                lock.lock();
                m_spareFrames.push_back(std::move(frame));
            }
        }

        void receiveAudio(int subchannel, BasicAudioParams format, tcb::span<const uint8_t> bytes) {
            if (format.bytes_per_sample != sizeof(int16_t) || format.frequency == 0) { return; }
            const size_t channels = format.is_stereo ? 2 : 1;
            const size_t stride = sizeof(int16_t) * channels;
            const size_t frameCount = bytes.size() / stride;

            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_activeSubchannel != subchannel) { return; }
            if (m_sampleRate != format.frequency) {
                m_sampleRate = format.frequency;
                m_audio.clear();
                ++m_audioGeneration;
            }
            // Bound latency when the sink cannot keep up. Keep the latest
            // half second so there is no growing backlog after a stall.
            const size_t maxFrames = m_sampleRate / 2;
            const size_t firstFrame = frameCount > maxFrames ? frameCount - maxFrames : 0;
            const size_t incoming = frameCount - firstFrame;
            if (m_audio.size() + incoming > maxFrames) {
                m_audio.erase(m_audio.begin(), m_audio.begin() + (m_audio.size() + incoming - maxFrames));
            }
            for (size_t i = firstFrame; i < frameCount; ++i) {
                int16_t pcm[2];
                std::memcpy(pcm, bytes.data() + i * stride, stride);
                if (!format.is_stereo) { pcm[1] = pcm[0]; }
                m_audio.push_back({pcm[0] / 32768.0f, pcm[1] / 32768.0f});
            }
        }

        std::vector<Service> listServices(const DAB_Database& database) {
            std::vector<Service> services;
            // A service may carry several audio components. Play the one with
            // the lowest component ID, the primary one.
            std::vector<int> componentIds;
            for (const auto& component : database.service_components) {
                if (!component.is_complete || component.transport_mode != TransportMode::STREAM_MODE_AUDIO) { continue; }
                if (!m_radio.Get_Audio_Channel(component.subchannel_id)) { continue; }
                const uint32_t id = component.service_id.get_unique_identifier();
                auto existing = std::find_if(services.begin(), services.end(), [&](const Service& entry) { return entry.id == id; });
                std::size_t index = services.size();
                if (existing != services.end()) {
                    index = std::size_t(existing - services.begin());
                    if (component.component_id >= componentIds[index]) { continue; }
                }
                else {
                    services.emplace_back();
                    componentIds.push_back(0);
                }
                componentIds[index] = component.component_id;

                Service& entry = services[index];
                entry.id = id;
                entry.subchannel = component.subchannel_id;
                entry.dabPlus = component.audio_service_type == AudioServiceType::DAB_PLUS;
                const auto service = std::find_if(database.services.begin(), database.services.end(), [&](const auto& candidate) {
                    return candidate.id.get_unique_identifier() == id;
                });
                entry.label = service == database.services.end() ? std::string{} : trimLabel(service->label);
                const auto subchannel = std::find_if(database.subchannels.begin(), database.subchannels.end(), [&](const auto& candidate) {
                    return candidate.id == component.subchannel_id;
                });
                if (subchannel != database.subchannels.end() && subchannel->is_complete) {
                    if (subchannel->is_uep) {
                        entry.bitrateKbps = GetUEPDescriptor(*subchannel).bitrate;
                        entry.protection = "UEP " + std::to_string(subchannel->uep_prot_index);
                    }
                    else {
                        entry.bitrateKbps = int(CalculateEEPBitrate(*subchannel));
                        entry.protection = "EEP " + std::to_string(subchannel->eep_prot_level + 1) +
                                           (subchannel->eep_type == EEP_Type::TYPE_A ? "-A" : "-B");
                    }
                }
            }
            std::sort(services.begin(), services.end(), labelLess);
            return services;
        }

        // Service decoding thread.
        void decodeFrame(tcb::span<const viterbi_bit_t> bits) {
            // BasicRadio completes all channel callbacks before Process returns.
            // This thread owns the channel controls and the ensemble database.
            m_radio.Process(bits);
            const auto& database = m_radio.GetDatabase();
            const uint16_t ensembleId = database.ensemble.id.get_unique_identifier();
            auto services = listServices(database);

            const auto find = [&](uint32_t id) {
                return std::find_if(services.begin(), services.end(), [id](const Service& service) { return service.id == id; });
            };
            // The user's choice comes first, then the one saved for this
            // ensemble, then whatever already plays, then the first service.
            uint32_t desired = m_requested.load();
            if (find(desired) == services.end() && ensembleId && m_preference) { desired = m_preference(ensembleId); }
            if (find(desired) == services.end()) { desired = m_selected; }
            if (find(desired) == services.end()) { desired = services.empty() ? 0 : services.front().id; }
            const auto target = find(desired);
            const int subchannel = target == services.end() ? -1 : target->subchannel;

            // Follow the service if a reconfiguration moved it to another subchannel.
            Basic_Audio_Channel* next = subchannel >= 0 ? m_radio.Get_Audio_Channel(subchannel_id_t(subchannel)) : nullptr;
            if (subchannel != m_playingSubchannel) {
                if (m_playingSubchannel >= 0) {
                    if (auto* previous = m_radio.Get_Audio_Channel(subchannel_id_t(m_playingSubchannel))) {
                        previous->GetControls().StopAll();
                    }
                }
                Slide slide;
                if (next) {
                    next->GetControls().RunAll();
                    auto& manager = next->GetSlideshowManager();
                    std::lock_guard<std::mutex> slidesLock(manager.GetSlideshowsMutex());
                    if (!manager.GetSlideshows().empty()) { slide = toSlide(manager.GetSlideshows().front()); }
                }
                m_playingSubchannel = subchannel;
                std::lock_guard<std::mutex> lock(m_mutex);
                m_activeSubchannel = subchannel;
                m_status.dynamicLabel.clear();
                m_status.slide = std::move(slide);
                m_audio.clear();
                ++m_audioGeneration;
            }
            m_selected = desired;
            const AudioStatus audio = next ? audioStatus(*next) : AudioStatus{};
            const std::string time = formatTime(m_radio.GetMiscInfo().datetime);

            std::lock_guard<std::mutex> lock(m_mutex);
            m_status.ensembleId = ensembleId;
            m_status.ensemble = trimLabel(database.ensemble.label);
            m_status.time = time;
            m_status.services = std::move(services);
            m_status.selected = desired;
            m_status.audio = audio;
            m_status.lastFrame = std::chrono::steady_clock::now();
        }

        mutable std::mutex m_mutex;
        Reception m_status;
        std::deque<dsp::stereo_t> m_audio;
        unsigned m_sampleRate = 48000;
        unsigned m_audioGeneration = 0;
        // Subchannel whose callbacks feed m_status and m_audio, under m_mutex.
        int m_activeSubchannel = -1;

        // Service decoding thread only.
        int m_playingSubchannel = -1;
        uint32_t m_selected = 0;

        std::atomic<uint32_t> m_requested{0};
        const ServicePreference m_preference;

        std::mutex m_frameMutex;
        std::condition_variable m_frameCv;
        std::deque<std::vector<viterbi_bit_t>> m_frames;
        std::vector<std::vector<viterbi_bit_t>> m_spareFrames;
        bool m_closing = false;

        BasicRadio m_radio{get_dab_parameters(kTransmissionMode), 1};
        std::unique_ptr<OFDM_Demod> m_demodulator;
        std::thread m_radioThread;
    };

    Receiver::Receiver(ServicePreference preference) : m_impl(std::make_unique<Impl>(std::move(preference))) {}
    Receiver::~Receiver() = default;

    void Receiver::process(const std::complex<float>* iq, std::size_t count) {
        m_impl->process(iq, count);
    }

    void Receiver::select(uint32_t serviceId) {
        m_impl->m_requested.store(serviceId);
    }

    Reception Receiver::reception() const {
        std::lock_guard<std::mutex> lock(m_impl->m_mutex);
        return m_impl->m_status;
    }

    Audio Receiver::readAudio(dsp::stereo_t* output, int capacity) {
        std::lock_guard<std::mutex> lock(m_impl->m_mutex);
        const int count = std::min(capacity, static_cast<int>(m_impl->m_audio.size()));
        std::copy_n(m_impl->m_audio.begin(), count, output);
        m_impl->m_audio.erase(m_impl->m_audio.begin(), m_impl->m_audio.begin() + count);
        return {count, static_cast<int>(m_impl->m_sampleRate), m_impl->m_audioGeneration};
    }
}
