// Native MiriSDR source derived from cropinghigh's module in ericek111/SDRPlusPlus.
// Receiver settings and IF selection follow libmirisdr-6's Soapy driver.
#include "legacy_settings.h"
#include "rate_hints.h"

#include <config.h>
#include <core.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <module.h>
#include <signal_path/playback_request.h>
#include <signal_path/playback_session.h>
#include <signal_path/signal_path.h>
#include <utils/flog.h>

#include <mirisdr.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef __ANDROID__
#include <android_backend.h>
#endif

SDRPP_MOD_INFO{
    "mirisdr_source",
    "Direct USB source for MiriSDR and SDRplay receivers",
    "cropinghigh, ericek111, SDRIAK contributors",
    1, 1, 0,
    1
};

namespace {
    ConfigManager config;
    constexpr int defaultRate = 2048000;
    constexpr uint32_t defaultFrequency = 100000000;
    constexpr int maxRate = 30000000;
    constexpr size_t iqBlockSize = 16384;
    constexpr size_t iqQueueSize = 32;

    struct IqBlock {
        std::array<dsp::complex_t, iqBlockSize> samples;
        size_t count;
        uint64_t generation;
    };

    struct Choice {
        int value;
        std::string label;
    };

    enum IfMode { CustomIf, SdrplayZeroIf, LowIf2048, LowIf1620, LowIf450Wide, LowIf450Mid, LowIf450Narrow };

    struct IfPreset {
        uint32_t frequency;
        uint32_t bandwidth;
        uint32_t rate;
    };

    constexpr std::array<IfPreset, 7> ifPresets{{
        {}, {0, 0, 0}, {2048000, 1536000, 2000000}, {1620000, 1536000, 2000000},
        {450000, 600000, 1000000}, {450000, 300000, 500000}, {450000, 200000, 500000}
    }};
    const std::array<Choice, 7> ifModeChoices{{
        {SdrplayZeroIf, "Zero IF"}, {LowIf2048, "2048 kHz IF / 1.536 MHz BW"},
        {LowIf1620, "1620 kHz IF / 1.536 MHz BW"}, {LowIf450Wide, "450 kHz IF / 600 kHz BW"},
        {LowIf450Mid, "450 kHz IF / 300 kHz BW"}, {LowIf450Narrow, "450 kHz IF / 200 kHz BW"},
        {CustomIf, "Custom"}
    }};
    const std::array<Choice, 10> sdrplayRateChoices{{
        {2000000, "2 MS/s"}, {3000000, "3 MS/s"}, {4000000, "4 MS/s"}, {5000000, "5 MS/s"},
        {6000000, "6 MS/s"}, {7000000, "7 MS/s"}, {8000000, "8 MS/s"}, {9000000, "9 MS/s"},
        {10000000, "10 MS/s"}, {0, "Custom"}
    }};
    constexpr std::array<int, 9> sdrplayAutoBandwidths{{5000000, 5000000, 5000000, 5000000,
        6000000, 7000000, 8000000, 8000000, 8000000}};

    const std::array<Choice, 5> ifChoices{{
        {-1, "Auto"}, {0, "Zero IF"}, {450000, "450 kHz"},
        {1620000, "1620 kHz"}, {2048000, "2048 kHz"}
    }};
    const std::array<Choice, 10> bandwidthChoices{{
        {0, "Auto"}, {200000, "200 kHz"}, {300000, "300 kHz"},
        {600000, "600 kHz"}, {1536000, "1.536 MHz"}, {5000000, "5 MHz"},
        {6000000, "6 MHz"}, {7000000, "7 MHz"}, {8000000, "8 MHz"},
        {14000000, "14 MHz"}
    }};
    const std::array<Choice, 7> zeroIfBandwidthChoices{{
        {0, "Auto"}, {1536000, "1.536 MHz"}, {5000000, "5 MHz"}, {6000000, "6 MHz"},
        {7000000, "7 MHz"}, {8000000, "8 MHz"}, {14000000, "14 MHz"}
    }};
    const std::array<Choice, 3> converterChoices{{
        {MIRISDR_IQ_BOTH, "Both"}, {MIRISDR_IQ_ONLY_I, "I"}, {MIRISDR_IQ_ONLY_Q, "Q"}
    }};
    const std::array<Choice, 3> directChoices{{
        {MIRISDR_DS_AUTO, "Auto"}, {MIRISDR_DS_OFF, "Off"}, {MIRISDR_DS_ON, "On"}
    }};
    const std::array<Choice, 3> dcChoices{{
        {MIRISDR_DC_AUTO, "Auto"}, {MIRISDR_DC_OFF, "Off"}, {MIRISDR_DC_ON, "On"}
    }};
    const std::array<Choice, 3> duoInputs{{{0, "Tuner 1 (50 ohm)"}, {1, "Tuner 1 (Hi-Z)"}, {2, "Tuner 2 (50 ohm)"}}};
    constexpr std::array<const char*, 5> transfers{{"Default", "ISOC", "ISOC1", "ISOC2", "BULK"}};
    constexpr std::array<const char*, 6> formats{{"AUTO", "252_S16", "336_S16", "384_S16", "504_S16", "504_S8"}};
    constexpr std::array<const char*, 3> bypasses{{"AUTO", "OFF", "ON"}};

    struct Settings {
        int sampleRate = defaultRate;
        int bandwidthHz = 0;
        int ifMode = CustomIf;
        int ifHz = -1;
        int converters = MIRISDR_IQ_BOTH;
        int tuner = 0;
        int transfer = 0;
        int format = 0;
        int bypass = 0;
        int dcRemoval = MIRISDR_DC_AUTO;
        float ppm = 0.0f;
        bool swapIq = false;
        bool romOnClose = false;
        bool stageGain = false;
        int totalGain = 40;
        bool gain_lna = false;
        bool gain_mixer = false;
        int gain_mb = 0;
        int gain_bb = 0;
        bool amp = true;
        bool biasTee = false;
        int antenna = MIRISDR_ANTENNA_A;
        int attenuation = 0;
        int notches = 0;
        int directSampling = MIRISDR_DS_AUTO;
        bool refOut = false;
        bool portTie = false;
    };
    template <class Values, class Visitor>
    void visitSettings(Values& s, Visitor&& visit) {
        visit("sampleRate", s.sampleRate);
        visit("ifMode", s.ifMode);
        visit("ifHz", s.ifHz);
        visit("converters", s.converters);
        visit("tuner", s.tuner);
        visit("transfer", s.transfer);
        visit("format", s.format);
        visit("bypass", s.bypass);
        visit("dcRemoval", s.dcRemoval);
        visit("ppm", s.ppm);
        visit("swapIq", s.swapIq);
        visit("romOnClose", s.romOnClose);
        visit("stageGain", s.stageGain);
        visit("totalGain", s.totalGain);
        visit("gain_lna", s.gain_lna);
        visit("gain_mixer", s.gain_mixer);
        visit("gain_mb", s.gain_mb);
        visit("gain_bb", s.gain_bb);
        visit("amp", s.amp);
        visit("biasTee", s.biasTee);
        visit("antenna", s.antenna);
        visit("attenuation", s.attenuation);
        visit("notches", s.notches);
        visit("directSampling", s.directSampling);
        visit("refOut", s.refOut);
        visit("portTie", s.portTie);
    }

    template <class Choices>
    bool choose(const std::string& label, int& value, const Choices& choices) {
        std::string items;
        int index = 0;
        int selected = -1;
        for (const auto& choice : choices) {
            if (choice.value == value) { selected = index; }
            items += choice.label;
            items += '\0';
            ++index;
        }
        if (!SmGui::Combo(label.c_str(), &selected, items.c_str()) || selected < 0 || selected >= index) {
            return false;
        }
        value = choices[selected].value;
        return true;
    }

    template <size_t Size>
    bool chooseIndex(const std::string& label, int& value, const std::array<const char*, Size>& choices) {
        std::array<Choice, Size> items;
        for (size_t i = 0; i < Size; ++i) { items[i] = {static_cast<int>(i), choices[i]}; }
        return choose(label, value, items);
    }

    void normalize(Settings& s) {
        s.sampleRate = std::clamp(s.sampleRate, 1, maxRate);
        s.bandwidthHz = std::clamp(s.bandwidthHz, 0, 14000000);
        s.ifMode = std::clamp(s.ifMode, static_cast<int>(CustomIf), static_cast<int>(LowIf450Narrow));
        if (std::none_of(ifChoices.begin(), ifChoices.end(), [&](const Choice& c) { return s.ifHz == c.value; })) {
            s.ifHz = -1;
        }
        s.converters = std::clamp(s.converters, MIRISDR_IQ_BOTH, MIRISDR_IQ_ONLY_Q);
        s.tuner = std::clamp(s.tuner, 0, 1);
        s.transfer = std::clamp(s.transfer, 0, static_cast<int>(transfers.size()) - 1);
        s.format = std::clamp(s.format, 0, static_cast<int>(formats.size()) - 1);
        s.bypass = std::clamp(s.bypass, 0, static_cast<int>(bypasses.size()) - 1);
        s.dcRemoval = std::clamp(s.dcRemoval, MIRISDR_DC_AUTO, MIRISDR_DC_OFF);
        s.ppm = std::isfinite(s.ppm) ? std::clamp(s.ppm, -1000.0f, 1000.0f) : 0.0f;
        s.totalGain = std::clamp(s.totalGain, 0, 130);
        s.gain_mb = std::clamp(s.gain_mb, 0, 24);
        s.gain_bb = std::clamp(s.gain_bb, 0, 59);
        s.antenna = std::clamp(s.antenna, MIRISDR_ANTENNA_A, MIRISDR_ANTENNA_TEST);
        s.attenuation = std::clamp(s.attenuation, 0, 36);
        if (s.directSampling != MIRISDR_DS_OFF && s.directSampling != MIRISDR_DS_ON) {
            s.directSampling = MIRISDR_DS_AUTO;
        }
    }

    int outputRate(const Settings& s) {
        const auto rate = ifPresets[s.ifMode].rate;
        return rate ? static_cast<int>(rate) : s.sampleRate;
    }

    uint32_t bandwidth(const Settings& s) {
        if (s.ifMode > SdrplayZeroIf) { return ifPresets[s.ifMode].bandwidth; }
        if (s.ifMode == SdrplayZeroIf && !s.bandwidthHz && s.sampleRate >= 2000000
            && s.sampleRate <= 10000000 && s.sampleRate % 1000000 == 0) {
            return sdrplayAutoBandwidths[s.sampleRate / 1000000 - 2];
        }
        return static_cast<uint32_t>(s.bandwidthHz);
    }

    uint32_t chooseIf(const Settings& s, uint32_t frequency) {
        if (s.ifMode != CustomIf) { return ifPresets[s.ifMode].frequency; }
        if (s.ifHz >= 0) { return static_cast<uint32_t>(s.ifHz); }
        const uint32_t rate = static_cast<uint32_t>(s.sampleRate);
        const uint32_t converters = s.converters == MIRISDR_IQ_BOTH ? 1 : 2;
        // Moving the IF in this band suppresses the MSi001's third-harmonic response.
        if (frequency >= 2000000 && frequency < 5500000 && rate >= 6758400 / 512 + 1 && rate <= 2048000) {
            return 2048000;
        }
        if (rate >= 1300000) { return 0; }
        // Prefer rates that require neither the NCO nor the resampler.
        for (uint32_t ifHz : {450000u, 1620000u}) {
            const uint32_t clock = 4 * ifHz / converters;
            const uint32_t divisor = clock / rate;
            if (divisor && divisor <= 256 / converters && (divisor & (divisor - 1)) == 0 && clock % rate == 0) {
                return ifHz;
            }
        }
        // Use the lower converter clock when its 600 kHz filter passes at least 80% of the span.
        return rate <= 750000 ? 450000 : 1620000;
    }

    // What each gain stage adds in the band of the tune in force, from mirisdr_tune_check().
    // Bands lack stages or step them otherwise: the AM inputs have no LNA, and the mix
    // buffer steps 0/24 dB on AM2 but 0/6/12/18 dB on AM1 and the Hi-Z inputs.
    struct StageRanges {
        bool valid = false;
        int amp = 0;
        int lna = 0;
        int mixer = 0;
        int baseband = 0;
        int maxTotal = 0;
        std::vector<int> mixbuffer;
    };

    struct Receiver {
        std::string serial;
        std::string port;
        std::string label;
        std::string legacyKey;
        int flavour = MIRISDR_HW_AUTO;
        bool sdrplay = false;

        std::string key() const { return serial.empty() ? port : serial; }
    };

#ifdef __ANDROID__
    // Same device IDs as the libmirisdr receiver table. The firmware retains the IDs.
    const std::vector<backend::DevVIDPID> receiverIds{
        {0x1df7, 0x2500}, {0x1df7, 0x3000}, {0x1df7, 0x3010}, {0x1df7, 0x3020},
        {0x1df7, 0x3030}, {0x1df7, 0x3040}, {0x1df7, 0x3050}, {0x1df7, 0x3060},
        {0x16d0, 0x158c}, {0x2040, 0xd300}, {0x07ca, 0x8591}, {0x04bb, 0x0537},
        {0x0511, 0x0037}
    };
#endif
}

class MirisdrSourceModule : public ModuleManager::Instance {
public:
    explicit MirisdrSourceModule(std::string name) : name(std::move(name)) {
        handler.ctx = this;
        handler.stream = &stream;
        handler.startHandler = [](void* ctx) { self(ctx).start(); };
        handler.stopHandler = [](void* ctx) { self(ctx).stop(); };
        handler.selectHandler = [](void* ctx) {
            auto& source = self(ctx);
            source.ensureListed();
            core::setInputSampleRate(outputRate(source.settings));
        };
        handler.deselectHandler = [](void* ctx) {
            self(ctx).stop();
            sigpath::sourceManager.clearTuningLimits();
        };
        handler.tuneHandler = [](double frequency, void* ctx) {
            if (std::isfinite(frequency) && frequency >= 0 && frequency <= UINT32_MAX) {
                self(ctx).requestedFrequency.store(static_cast<uint32_t>(std::llround(frequency)));
            }
        };
        handler.menuHandler = [](void* ctx) { self(ctx).menu(); };
        handler.uiTickHandler = [](void* ctx) { self(ctx).service(); };
        // Receivers are listed when the source is first selected: listing with
        // MIRISDR_LIST_PROBE_SERIAL briefly opens receivers on their ROM.
        sigpath::sourceManager.registerSource("Mirisdr", &handler, [](void* ctx) -> SourceManager::ServerUpdate {
            auto& source = self(ctx);
            return {source.service(), std::exchange(source.menuChanged, false)};
        });
    }

    ~MirisdrSourceModule() override {
        stop();
        sigpath::sourceManager.unregisterSource("Mirisdr");
    }

    void postInit() override {}
    void enable() override { enabled = true; }
    void disable() override {
        enabled = false;
        if (playback.requested() && !core::args["server"].b()) { sources::playbackSession().stop(); }
        else { stop(); }
    }
    bool isEnabled() override { return enabled; }

private:
    static MirisdrSourceModule& self(void* ctx) { return *static_cast<MirisdrSourceModule*>(ctx); }

    void ensureListed() {
        if (!listed) { refresh(config.read().value("device", std::string{})); }
    }

    void refresh(const std::string& preferred) {
        listed = true;
        receivers.clear();
#ifdef __ANDROID__
        // Android hands the source a permitted fd after Play is requested.
        receivers.push_back({"android", {}, "MiriSDR / SDRplay USB", "fake fake fake"});
#else
        mirisdr_list_config_t list;
        mirisdr_list_config_default(&list);
        list.flags = MIRISDR_LIST_PROBE_SERIAL;
        const int count = mirisdr_list_receivers_ex(&list, nullptr, 0);
        if (count > 0) {
            std::vector<mirisdr_receiver_t> devices(count);
            const int found = mirisdr_list_receivers_ex(&list, devices.data(), count);
            for (int i = 0; i < std::min(count, found); ++i) {
                const auto& d = devices[i];
                Receiver receiver{d.serial, d.usb_port, d.name ? d.name : "MiriSDR", {}, d.hw_flavour};
                receiver.sdrplay = receiver.label.find("RSP") != std::string::npos;
                receiver.label += " (" + (receiver.serial.empty() ? receiver.port : receiver.serial) + ")";
                receiver.legacyKey = std::string(d.manufacturer ? d.manufacturer : "") + " "
                    + (d.product ? d.product : "") + " " + receiver.serial;
                receivers.push_back(std::move(receiver));
            }
        }
#endif
        deviceId = 0;
        for (size_t i = 0; i < receivers.size(); ++i) {
            if (receivers[i].key() == preferred || receivers[i].legacyKey == preferred) {
                deviceId = static_cast<int>(i);
                break;
            }
        }
        loadSettings();
    }

    void loadSettings() {
        startupEdits.clear();
        settings = {};
        knownCaps = false;
        if (receivers.empty()) { return; }
        const auto& receiver = receivers[deviceId];
        auto access = config.read();
        const auto devices = access.section("devices");
        auto saved = devices.section(receiver.key());
        if (!saved.peek()) { saved = devices.section(receiver.legacyKey); }
        if (!saved.peek() && receiver.sdrplay) {
            settings.ifMode = SdrplayZeroIf;
            settings.sampleRate = 2000000;
            settings.dcRemoval = MIRISDR_DC_ON;
            settings.directSampling = MIRISDR_DS_OFF;
            settings.stageGain = true;
            settings.amp = false;
        }
        visitSettings(settings, [&](const char* key, auto& value) { saved.tryGet(key, value); });
        if (const auto* profile = saved.peek()) {
            settings.bandwidthHz = mirisdr_source::savedBandwidthHz(*profile);
            if (!saved.contains("stageGain") && !saved.contains("bandwidthHz")
                && mirisdr_source::hasEricekSettings(*profile)) {
                settings.stageGain = true;
            }
        }
        normalize(settings);
        customRate = std::none_of(sdrplayRateChoices.begin(), sdrplayRateChoices.end(), [&](const Choice& choice) {
            return choice.value == settings.sampleRate;
        });
    }

    void saveSettings() {
        if (receivers.empty()) { return; }
        const std::string key = receivers[deviceId].key();
        auto access = config.edit();
        access.set("device", key);
        auto saved = access.section("devices", key);
        saved.set("bandwidthHz", settings.bandwidthHz);
        visitSettings(settings, [&](const char* field, const auto& value) { saved.set(field, value); });
    }

    void start() {
        ensureListed();
        if (!enabled || !playback.request()) { return; }
        startupError.clear();
        const auto rateId = customRateId();
        if (startupEdits.has(rateId.c_str())) {
            const auto rate = startupEdits.integer(rateId.c_str(), settings.sampleRate);
            if (!rate || !validCustomRate(*rate)) {
                startupError = "Enter a valid custom sample rate before pressing Play";
                return;
            }
            settings.sampleRate = *rate;
            saveSettings();
            core::setInputSampleRate(outputRate(settings));
            startupEdits.clear();
        }
#ifdef __ANDROID__
        openDeadline = sources::PlaybackRequest::Clock::now() + std::chrono::seconds(30);
        openGeneration = -1;
        rebooted = false;
#endif
    }

    std::string startReceiver() {
        if (receivers.empty()) { return "Select a MiriSDR or SDRplay receiver before starting"; }
        mirisdr_open_config_t open;
        mirisdr_open_config_default(&open);
        if (settings.romOnClose) { open.flags |= MIRISDR_OPEN_ROM_ON_CLOSE; }
#ifdef __ANDROID__
        const auto now = sources::PlaybackRequest::Clock::now();
        if (now >= openDeadline) {
            return rebooted ? "Timed out waiting for the MiriSDR USB receiver after firmware reboot"
                            : "Timed out waiting for permission to open the MiriSDR USB receiver";
        }
        const int generation = backend::usbHotplugGeneration.load(std::memory_order_relaxed);
        if (generation == openGeneration) { return {}; }
        openGeneration = generation;
        // Android names no USB port, and a receiver's path and serial change when
        // the library's firmware reboots it, so a second receiver could be taken
        // for the first one coming back, and get its firmware loaded too. Open
        // only when one receiver is attached; the re-open then takes any of the
        // IDs, as a board booting firmware from its EEPROM is rebooted past it
        // and reappears with the ROM's own 1df7:2500.
        if (!rebooted && backend::countUsbDevices(receiverIds) > 1) {
            return "More than one MiriSDR or SDRplay receiver is connected. Android opens one at a time: "
                   "unplug the others";
        }
        if (!usb.acquire(receiverIds)) { return {}; }
        open.fd = usb.fd();
#else
        const auto& receiver = receivers[deviceId];
        open.serial = receiver.serial.empty() ? nullptr : receiver.serial.c_str();
        open.usb_port = receiver.port.empty() ? nullptr : receiver.port.c_str();
        open.flags |= MIRISDR_OPEN_PROBE_SERIAL;
#endif
        const int result = mirisdr_open_ex(&device, &open);
#ifdef __ANDROID__
        if (result == MIRISDR_REOPEN) {
            rebooted = true;
            if (!usb.reset()) { return "Could not release the MiriSDR USB connection after firmware reboot"; }
            return {};
        }
#endif
        if (result < 0 || !device) {
            return "Could not open MiriSDR receiver (error " + std::to_string(result) + ")";
        }

        tunerCount = std::clamp(mirisdr_get_tuner_count(device), 1, 2);
        activeTuner = std::min(settings.tuner, tunerCount - 1);
        for (int t = 0; t < tunerCount; ++t) {
            if (mirisdr_get_frontend_caps(device, t, &caps[t]) < 0) {
                return "Could not read the MiriSDR receiver's capabilities";
            }
        }
        knownCaps = true;
        menuChanged = true;
        const auto& hardware = caps[activeTuner];
        setTuningLimits(hardware);
        const uint32_t frequency = requestedFrequency.load();
        lastTuneRequest = frequency;
        uint32_t initialFrequency = frequency;
        const auto* begin = std::begin(hardware.range);
        const auto* end = begin + std::clamp(hardware.range_count, 0, MIRISDR_RANGE_MAX);
        if (begin != end && std::none_of(begin, end, [&](const auto& r) {
            return frequency >= r[0] && frequency < r[1];
        })) {
            initialFrequency = std::clamp(defaultFrequency, hardware.range[0][0],
                hardware.range[hardware.range_count - 1][1] - 1);
            if (std::none_of(begin, end, [&](const auto& r) {
                return initialFrequency >= r[0] && initialFrequency < r[1];
            })) {
                initialFrequency = hardware.range[0][0];
            }
        }
        if (!tune(initialFrequency, activeTuner, rfState)) { return "MiriSDR rejected the initial tune"; }
        tunedFrequency = initialFrequency;

        const auto requested = streamConfig(activeTuner);
        mirisdr_stream_result_t actual{};
        if (mirisdr_set_stream(device, &requested, &actual) < 0 || !actual.rate) {
            return "MiriSDR rejected this sample rate, IF or USB format";
        }
        mirisdr_get_tune(device, activeTuner, nullptr, &rfState);
        updateStageRanges();
        applyRate(actual);
        if (initialFrequency != frequency) { sigpath::sourceManager.reportCenterFrequency(initialFrequency); }

        stream.flush();
        stopping.store(false);
        received.store(false);
        finished.store(false);
        readResult = 0;
        missingSamples.store(0);
        droppedSamples.store(0);
        queueHead = queueCount = queueOffset = 0;
        try {
            queue.resize(iqQueueSize);
            writer = std::thread([this] { writeIq(); });
            reader = std::thread([this] {
                if (!stopping.load()) {
                    readResult = mirisdr_read_async(device, readCallback, this, 0, 0);
                }
                finished.store(true);
            });
        }
        catch (const std::exception&) {
            return "Could not allocate the MiriSDR stream buffers or start its workers";
        }
        playback.startedStreaming();
        return {};
    }

    mirisdr_stream_config_t streamConfig(int tuner) const {
        mirisdr_stream_config_t requested{};
        mirisdr_stream_config_default(&requested);
        requested.rate = static_cast<uint32_t>(outputRate(settings));
        requested.baseband = 1;
        requested.tuners = 1 << tuner;
        requested.swap_iq = settings.swapIq;
        requested.transfer = settings.transfer ? transfers[settings.transfer] : nullptr;
        requested.format = formats[settings.format];
        requested.decimation_bypass = bypasses[settings.bypass];
        return requested;
    }

    static void setTuningLimits(const mirisdr_frontend_caps_t& hardware) {
        const int count = std::clamp(hardware.range_count, 0, MIRISDR_RANGE_MAX);
        if (count) {
            sigpath::sourceManager.setTuningLimits(hardware.range[0][0], hardware.range[count - 1][1] - 1.0);
        }
        else { sigpath::sourceManager.clearTuningLimits(); }
    }

    bool tune(uint32_t frequency, int tuner, mirisdr_tune_result_t& result) {
        const auto& hardware = caps[tuner];
        mirisdr_tune_config_t tuned{};
        if (mirisdr_get_tune(device, tuner, &tuned, nullptr) < 0) { return false; }
        // The driver's PPM setter returns an error. Compensate its RF tuning word
        // while keeping the requested center frequency in the UI and source manager.
        const double corrected = frequency / (1.0 + settings.ppm / 1000000.0);
        if (corrected > UINT32_MAX) { return false; }
        tuned.frequency = static_cast<uint32_t>(std::llround(corrected));
        tuned.if_freq = chooseIf(settings, frequency);
        tuned.low_if_auto = 0;
        tuned.iq = tuned.if_freq && settings.ifMode == CustomIf ? settings.converters : MIRISDR_IQ_BOTH;
        tuned.bandwidth = bandwidth(settings);
        tuned.dc_removal = settings.dcRemoval;
        auto& frontend = tuned.frontend;
        frontend.antenna = (hardware.antennas & (1u << settings.antenna)) ? settings.antenna : MIRISDR_ANTENNA_A;
        // The Hi-Z input ends at 30 MHz of LO, which a baseband low IF puts one IF
        // above the frequency sent, the PPM-corrected one.
        if (frontend.antenna == hardware.antenna_hiz && uint64_t{tuned.frequency} + tuned.if_freq >= 30000000) {
            frontend.antenna = MIRISDR_ANTENNA_A;
        }
        frontend.bias = hardware.bias && settings.biasTee;
        frontend.notch = hardware.notches & settings.notches;
        frontend.attenuator = hardware.attenuator_count > 1 ? settings.attenuation : 0;
        frontend.direct_sampling = hardware.direct_sampling ? settings.directSampling : MIRISDR_DS_OFF;
        frontend.flags = ((settings.refOut ? MIRISDR_FRONTEND_REF_OUT : 0)
            | (settings.portTie ? MIRISDR_FRONTEND_PORT_TIE : 0)) & hardware.flags;
        auto& gain = tuned.gain;
        gain.mode = settings.stageGain ? MIRISDR_GAIN_STAGES : MIRISDR_GAIN_TOTAL;
        gain.total = settings.totalGain;
        gain.lna = settings.gain_lna;
        gain.mixer = settings.gain_mixer;
        gain.mixbuffer = settings.gain_mb;
        gain.baseband = settings.gain_bb;
        gain.amp_bypass = hardware.amp_bypass_hz && frequency >= hardware.amp_bypass_hz && !settings.amp;
        return mirisdr_tune(device, tuner, &tuned, &result) == 0;
    }

    void applyRate(const mirisdr_stream_result_t& actual) {
        const bool changedRate = actual.rate != acceptedRate.load();
        if (changedRate || streamTuner != activeTuner) {
            // Wake any blocked swap before taking the writer lock. Queued blocks
            // of the previous rate or tuner are dropped, and the generation drops
            // any the writer took before this.
            stream.stopWriter();
            std::lock_guard lock(outputMutex);
            {
                std::lock_guard queueLock(queueMutex);
                queueHead = queueCount = queueOffset = 0;
                streamTuner = activeTuner;
                acceptedRate.store(actual.rate);
                ++iqGeneration;
            }
            if (changedRate) {
                // flush() is the reader's release of its buffer. It is safe here
                // only because the writer waits on outputMutex until
                // setInputSampleRate() has stopped and restarted the DSP reader.
                // A same-rate tuner switch restarts nothing, so it must not flush:
                // the DSP may still be reading the buffer the writer would fill.
                stream.flush();
                core::setInputSampleRate(actual.rate);
            }
            stream.clearWriteStop();
        }
        usbFormat = actual.format ? actual.format : "";
        usbBits = actual.bits;
        describeStream(actual);
    }

    // The IF settings that leave one converter running at a low IF.
    bool oneConverter() const { return settings.ifMode == CustomIf && settings.ifHz != 0 && settings.converters != MIRISDR_IQ_BOTH; }

    // What the stream costs, as SoapyMiriSDR::configure() reports it: a rate the
    // library moved, converters past their best clock, a USB format short of 14 bits,
    // the NCO or resampler with the rates that avoid them, and a 2048 kHz IF chosen
    // where 1620 kHz has the same filters for less.
    void describeStream(const mirisdr_stream_result_t& actual) {
        using mirisdr_source::formatRate;
        std::vector<std::string> notes;
        const auto requested = static_cast<uint32_t>(outputRate(settings));
        if (actual.rate + 16 < requested || actual.rate > requested + 16) {
            notes.push_back(formatRate(actual.rate) + " is the nearest this setup has to " + formatRate(requested));
        }
        if (actual.adc_clock > MIRISDR_ADC_CLOCK_BEST) {
            char clock[16];
            std::snprintf(clock, sizeof(clock), "%.1f", actual.adc_clock / 1e6);
            notes.push_back(std::string("Converters clock at ") + clock + " MHz, past their best 15 MHz: lower resolution");
        }
        if (actual.bits && actual.bits < 14) {
            notes.push_back("USB format " + std::string(actual.format ? actual.format : "?") + " keeps "
                + std::to_string(actual.bits) + " bits a sample at this rate");
        }
        const uint32_t ifHz = chooseIf(settings, tunedFrequency);
        const bool fixedIf = settings.ifMode != CustomIf || settings.ifHz >= 0;
        if (actual.nco || actual.resampled) {
            const char* needs = actual.nco && actual.resampled ? "NCO and resampler" : actual.nco ? "NCO" : "resampler";
            uint32_t below = 0;
            uint32_t above = 0;
            for (uint32_t rate : mirisdr_source::cheapRates(ifHz, oneConverter())) {
                if (rate < actual.rate && rate > below) { below = rate; }
                if (rate > actual.rate && (!above || rate < above)) { above = rate; }
            }
            if (below || above) {
                std::string avoid = below ? formatRate(below) : formatRate(above);
                if (below && above) { avoid += " or " + formatRate(above); }
                notes.push_back(std::string("Runs the ") + needs + " (more CPU); " + avoid + " need neither");
            }
            else if (fixedIf && ifHz) {
                notes.push_back("Every rate at the " + std::to_string(ifHz / 1000) + " kHz IF runs the NCO");
            }
        }
        if (ifHz == 2048000 && fixedIf) {
            notes.push_back("A 1620 kHz IF has the same filters at a lower converter rate");
        }
        if (notes != streamNotes) {
            streamNotes = std::move(notes);
            menuChanged = true;
        }
    }

    // The rates the custom field accepts for the IF settings, before a receiver is asked.
    mirisdr_source::RateRange customRateRange() const {
        const int ifHz = settings.ifMode == SdrplayZeroIf ? 0 : settings.ifHz;
        return mirisdr_source::rateRange(ifHz, oneConverter(), settings.transfer, settings.format, settings.bypass);
    }

    static SmGui::StartupIntRange customRateBounds(mirisdr_source::RateRange limits) {
        return limits.empty() ? SmGui::StartupIntRange{1, maxRate}
                              : SmGui::StartupIntRange{static_cast<int>(limits.lo), static_cast<int>(limits.hi)};
    }

    bool validCustomRate(int rate) const {
        const auto bounds = customRateBounds(customRateRange());
        return rate >= bounds.min && rate <= bounds.max;
    }

    bool switchTuner(int tuner) {
        mirisdr_stream_config_t previous{};
        if (mirisdr_get_stream(device, &previous, nullptr) < 0) { return false; }
        const auto requested = streamConfig(tuner);
        mirisdr_stream_result_t actual{};
        if (mirisdr_stream_check(device, &requested, &actual) < 0) { return false; }
        if (mirisdr_set_stream(device, &requested, &actual) < 0 || !actual.rate) {
            if (mirisdr_set_stream(device, &previous, &actual) == 0 && actual.rate) { applyRate(actual); }
            else { streamFault = true; }
            return false;
        }
        activeTuner = tuner;
        setTuningLimits(caps[tuner]);
        applyRate(actual);
        menuChanged = true;
        return true;
    }

    bool retune(uint32_t frequency) {
        const int tuner = std::min(settings.tuner, tunerCount - 1);
        mirisdr_tune_result_t result{};
        if (!tune(frequency, tuner, result) || (tuner != activeTuner && !switchTuner(tuner))) {
            status = "MiriSDR rejected the tune or antenna setting";
            menuChanged = true;
            // The receiver stays at tunedFrequency: move the display back to it.
            if (frequency != tunedFrequency) { sigpath::sourceManager.reportCenterFrequency(tunedFrequency); }
            return false;
        }
        tunedFrequency = frequency;
        rfState = result;
        mirisdr_stream_result_t actual{};
        if (mirisdr_get_stream(device, nullptr, &actual) == 0 && actual.rate) { applyRate(actual); }
        mirisdr_get_tune(device, activeTuner, nullptr, &rfState);
        updateStageRanges();
        if (!status.empty()) { status.clear(); menuChanged = true; }
        return true;
    }

    // Probes the gain stages of the band in force, as SoapyMiriSDR::stageRanges() does.
    // mirisdr_tune_check() only plans, so this costs no USB traffic.
    void updateStageRanges() {
        const std::array<int, 4> key{{activeTuner, static_cast<int>(rfState.band),
            rfState.frontend.antenna, rfState.frontend.direct_sampling}};
        if (stages.valid && key == stageKey) { return; }
        stageKey = key;
        stages = {};
        menuChanged = true;

        mirisdr_tune_config_t tc{};
        if (mirisdr_get_tune(device, activeTuner, &tc, nullptr) < 0) { return; }
        mirisdr_tune_result_t r{};
        tc.gain.mode = MIRISDR_GAIN_TOTAL;
        tc.gain.total = 1000;   // the most the band can do
        if (mirisdr_tune_check(device, activeTuner, &tc, &r) < 0) { return; }
        const int maxTotal = r.gain.total;

        tc.gain.mode = MIRISDR_GAIN_STAGES;
        tc.gain.lna = tc.gain.mixer = tc.gain.mixbuffer = tc.gain.baseband = 0;
        tc.gain.amp_bypass = 1;
        if (mirisdr_tune_check(device, activeTuner, &tc, &r) < 0) { return; }
        const int base = r.gain.total;
        const auto added = [&](int& field, int value) {
            const int previous = field;
            field = value;
            const int gain = mirisdr_tune_check(device, activeTuner, &tc, &r) == 0 ? r.gain.total - base : 0;
            field = previous;
            return gain;
        };

        StageRanges probed;
        probed.amp = added(tc.gain.amp_bypass, 0);
        probed.lna = added(tc.gain.lna, 1);
        probed.mixer = added(tc.gain.mixer, 1);
        // Only the values that add gain: a band without the stage snaps any to 0.
        for (int db = 1; db <= 24; ++db) {
            if (added(tc.gain.mixbuffer, db) == db) { probed.mixbuffer.push_back(db); }
        }
        probed.baseband = std::max(added(tc.gain.baseband, 59), 0);
        probed.maxTotal = maxTotal;
        probed.valid = true;
        stages = std::move(probed);
    }

    static void readCallback(unsigned char* buffer, uint32_t bytes, void* ctx) {
        auto& source = self(ctx);
        if (source.stopping.load()) { return; }
        mirisdr_buffer_info_t info{};
        if (mirisdr_get_buffer_info(source.device, &info) < 0 || info.type != MIRISDR_SAMPLE_F32) { return; }
        static_assert(sizeof(dsp::complex_t) == 2 * sizeof(float));
        size_t samples = bytes / sizeof(dsp::complex_t);
        {
            // The USB callback never waits for the DSP to take a block.
            std::lock_guard lock(source.queueMutex);
            if (info.rate != source.acceptedRate.load() || info.tuner != source.streamTuner) { return; }
            source.missingSamples.fetch_add(info.gap_samples, std::memory_order_relaxed);
            while (samples && source.queueCount < iqQueueSize) {
                auto& block = source.queue[(source.queueHead + source.queueCount) % iqQueueSize];
                block.count = std::min(samples, iqBlockSize);
                block.generation = source.iqGeneration.load();
                std::memcpy(block.samples.data(), buffer, block.count * sizeof(dsp::complex_t));
                buffer += block.count * sizeof(dsp::complex_t);
                samples -= block.count;
                ++source.queueCount;
            }
        }
        source.droppedSamples.fetch_add(samples, std::memory_order_relaxed);
        source.queueReady.notify_one();
    }

    void writeIq() {
        for (;;) {
            uint64_t generation;
            int count;
            {
                std::unique_lock lock(queueMutex);
                queueReady.wait(lock, [this] { return stopping.load() || queueCount > 0; });
                if (stopping.load()) { return; }
                const auto& block = queue[queueHead];
                generation = block.generation;
                count = static_cast<int>(std::min(block.count - queueOffset, static_cast<size_t>(stream.capacity())));
                std::memcpy(stream.writeBuf, block.samples.data() + queueOffset, count * sizeof(dsp::complex_t));
                queueOffset += count;
                if (queueOffset == block.count) {
                    queueOffset = 0;
                    queueHead = (queueHead + 1) % iqQueueSize;
                    --queueCount;
                }
            }
            std::lock_guard lock(outputMutex);
            if (stopping.load()) { return; }
            if (generation == iqGeneration.load() && stream.swap(count)) { received.store(true); }
        }
    }

    void stop() {
        const bool changed = playback.stop();
        if (reader.joinable() || writer.joinable()) {
            {
                std::lock_guard lock(queueMutex);
                stopping.store(true);
            }
            queueReady.notify_one();
            stream.stopWriter();
            // A cancel before read_async enters the library returns INACTIVE.
            if (reader.joinable()) {
                while (!finished.load() && mirisdr_cancel_async(device) < 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                reader.join();
            }
            if (writer.joinable()) { writer.join(); }
            stream.clearWriteStop();
            stream.flush();
        }
        if (device) {
            mirisdr_close(device);
            device = nullptr;
        }
#ifdef __ANDROID__
        usb.reset();
#endif
        acceptedRate.store(0);
        stages = {};
        streamNotes.clear();
        streamFault = false;
        if (changed) { menuChanged = true; }
    }

    std::string service() {
        if (!playback.requested()) { return {}; }
        std::string error;
        if (playback.starting()) {
            status.clear();
            error = startupError.empty() ? startReceiver() : std::exchange(startupError, {});
        }
        else if (streamFault) { error = "Could not restore the MiriSDR stream after switching tuner"; }
        else if (finished.load()) {
            error = readResult < 0 ? "MiriSDR USB stream ended (error " + std::to_string(readResult) + ")"
                                   : "MiriSDR USB stream ended";
        }
        else {
            if (playback.waitingForIq() && received.load()) {
                playback.receivedIq();
                menuChanged = true;
            }
            if (playback.overdue()) { error = "No IQ samples arrived from the MiriSDR receiver"; }
            const uint32_t frequency = requestedFrequency.load();
            if (frequency != lastTuneRequest) {
                lastTuneRequest = frequency;
                retune(frequency);
            }
        }
        if (!error.empty()) {
            stop();
            status = error;
            flog::error("{}", error);
            playback.reportFailure(error);
        }
        return error;
    }

    std::string label(const char* item) const { return std::string(item) + "##mirisdr_" + name; }

    std::string customRateId() const {
        auto id = label("Custom sample rate (S/s)");
        // A remote draft belongs to the receiver whose rate was edited.
        if (!receivers.empty()) { id += '_' + receivers[deviceId].key(); }
        return id;
    }

    bool toggleBit(const char* item, int& mask, int bit) {
        bool selected = (mask & bit) != 0;
        if (!SmGui::Checkbox(label(item).c_str(), &selected)) { return false; }
        if (selected) { mask |= bit; }
        else { mask &= ~bit; }
        return true;
    }

    bool rfMenu(bool duo) {
        bool changed = false;
        if (duo) {
            int port = settings.tuner == 1 ? 2 : settings.antenna == MIRISDR_ANTENNA_HIZ ? 1 : 0;
            SmGui::ForceSync();
            if (choose(label("Antenna"), port, duoInputs)) {
                settings.tuner = port == 2 ? 1 : 0;
                settings.antenna = port == 1 ? MIRISDR_ANTENNA_HIZ : MIRISDR_ANTENNA_A;
                changed = true;
            }
        }
        if (knownCaps) {
            const auto& hardware = caps[std::min(settings.tuner, tunerCount - 1)];
            if (!duo) {
                std::vector<Choice> antennas;
                constexpr std::array<const char*, 4> antennaLabels{{"Port A", "Port B", "Port C", "Test oscillator"}};
                for (int a = 0; a < static_cast<int>(antennaLabels.size()); ++a) {
                    if (hardware.antennas & (1u << a)) {
                        antennas.push_back({a, a == hardware.antenna_hiz ? "Hi-Z" : antennaLabels[a]});
                    }
                }
                if (antennas.size() > 1) { changed |= choose(label("Antenna"), settings.antenna, antennas); }
            }
            if (hardware.bias) { changed |= SmGui::Checkbox(label("Bias-T").c_str(), &settings.biasTee); }
            if (hardware.direct_sampling) {
                changed |= choose(label("Direct sampling"), settings.directSampling, directChoices);
            }
            if (hardware.notches & MIRISDR_NOTCH_FM) { changed |= toggleBit("FM notch", settings.notches, MIRISDR_NOTCH_FM); }
            if (hardware.notches & MIRISDR_NOTCH_MW) { changed |= toggleBit("MW notch", settings.notches, MIRISDR_NOTCH_MW); }
            if (hardware.notches & MIRISDR_NOTCH_DAB) { changed |= toggleBit("DAB notch", settings.notches, MIRISDR_NOTCH_DAB); }
            if (hardware.flags & MIRISDR_FRONTEND_REF_OUT) {
                changed |= SmGui::Checkbox(label("24 MHz reference out").c_str(), &settings.refOut);
            }
            if (hardware.flags & MIRISDR_FRONTEND_PORT_TIE) {
                changed |= SmGui::Checkbox(label("Tie RSPduo antenna ports").c_str(), &settings.portTie);
            }
            if (hardware.attenuator_count > 1) {
                std::vector<Choice> pads;
                for (int a = 0; a < hardware.attenuator_count; ++a) {
                    const int db = hardware.attenuator[a];
                    pads.push_back({db, std::to_string(db) + " dB"});
                }
                changed |= choose(label("Attenuator"), settings.attenuation, pads);
            }
        }
        changed |= SmGui::Checkbox(label("Individual gain stages").c_str(), &settings.stageGain);
        // While streaming, offer only the stages and steps the current band has. The
        // settings keep what was asked, and each tune takes the nearest the band has.
        const bool live = stages.valid;
        if (settings.stageGain) {
            const bool hasAmp = live ? stages.amp > 0
                                     : knownCaps && caps[std::min(settings.tuner, tunerCount - 1)].amp_bypass_hz;
            if (hasAmp) { changed |= stageCheckbox("RF preamp", settings.amp, live ? stages.amp : 0); }
            if (!live || stages.lna > 0) { changed |= stageCheckbox("LNA", settings.gain_lna, live ? stages.lna : 0); }
            if (!live || stages.mixer > 0) {
                changed |= stageCheckbox("Mixer gain", settings.gain_mixer, live ? stages.mixer : 0);
            }

            std::vector<Choice> mixBuffer{{0, "0 dB"}};
            for (int db : live ? stages.mixbuffer : std::vector<int>{6, 12, 18, 24}) {
                mixBuffer.push_back({db, std::to_string(db) + " dB"});
            }
            if (mixBuffer.size() > 1) {
                int shown = 0;
                for (const auto& step : mixBuffer) {
                    if (std::abs(step.value - settings.gain_mb) < std::abs(shown - settings.gain_mb)) { shown = step.value; }
                }
                if (choose(label("Mix buffer gain"), shown, mixBuffer)) {
                    settings.gain_mb = shown;
                    changed = true;
                }
            }

            const int maxBaseband = live ? stages.baseband : 59;
            if (maxBaseband > 0) {
                int baseband = std::min(settings.gain_bb, maxBaseband);
                if (SmGui::SliderInt(label("IF gain (dB)").c_str(), &baseband, 0, maxBaseband)) {
                    settings.gain_bb = baseband;
                    changed = true;
                }
            }
        }
        else {
            const int maxGain = live ? stages.maxTotal
                                     : 102 + (knownCaps ? caps[std::min(settings.tuner, tunerCount - 1)].amp_max_db : 0);
            int total = std::min(settings.totalGain, maxGain);
            if (SmGui::SliderInt(label("Gain (dB)").c_str(), &total, 0, maxGain)) {
                settings.totalGain = total;
                changed = true;
            }
        }
        if (live) {
            const auto& g = rfState.gain;
            SmGui::Text(("In force: LNA " + std::to_string(g.lna) + ", mixer " + std::to_string(g.mixer)
                + ", mix buffer " + std::to_string(g.mixbuffer) + " dB, IF " + std::to_string(g.baseband) + " dB"
                + (stages.amp > 0 ? (g.amp_bypass ? ", preamp bypassed" : ", preamp in") : "")).c_str());
        }
        return changed;
    }

    // A stage switch, with the dB it adds in the current band when that is known.
    bool stageCheckbox(const char* item, bool& value, int db) {
        const bool changed = SmGui::Checkbox(label(item).c_str(), &value);
        if (db > 0) {
            SmGui::SameLine();
            SmGui::Text(("+" + std::to_string(db) + " dB").c_str());
        }
        return changed;
    }

    void menu() {
        ensureListed();
        const bool busy = playback.requested();
        if (busy) { SmGui::BeginDisabled(); }
        std::vector<Choice> devices;
        for (size_t i = 0; i < receivers.size(); ++i) {
            devices.push_back({static_cast<int>(i), receivers[i].label});
        }
        SmGui::ForceSync();
        if (choose(label("Receiver"), deviceId, devices)) {
            loadSettings();
            saveSettings();
            core::setInputSampleRate(outputRate(settings));
            menuChanged = true;
        }
        SmGui::SameLine();
        SmGui::ForceSync();
        if (SmGui::Button(label("Refresh").c_str())) {
            refresh(receivers.empty() ? std::string{} : receivers[deviceId].key());
            core::setInputSampleRate(outputRate(settings));
            menuChanged = true;
        }
        const Settings previous = settings;
        const bool duo = !receivers.empty() && (receivers[deviceId].flavour == MIRISDR_HW_RSPDUO
            || (knownCaps && tunerCount > 1));
        SmGui::ForceSync();
        bool changed = choose(label("IF Mode"), settings.ifMode, ifModeChoices);
        if (settings.ifMode <= SdrplayZeroIf) {
            int preset = customRate ? 0 : settings.sampleRate;
            SmGui::ForceSync();
            if (choose(label("Sample rate"), preset, sdrplayRateChoices)) {
                startupEdits.clear();
                customRate = preset == 0;
                if (preset) { settings.sampleRate = preset; }
                changed = true;
                menuChanged = true;
            }
            if (customRate) {
                const auto limits = customRateRange();
                int rate = settings.sampleRate;
                if (SmGui::InputIntOnPlay(customRateId().c_str(), &rate, 1000, 100000, startupEdits, customRateBounds(limits))
                    && validCustomRate(rate)) {
                    settings.sampleRate = rate;
                    changed = true;
                }
                if (limits.empty()) {
                    SmGui::Text("No rate fits this USB transfer, format and decimation bypass");
                }
                else {
                    SmGui::Text(("Accepts " + mirisdr_source::formatRate(limits.lo) + " to "
                        + mirisdr_source::formatRate(limits.hi)).c_str());
                }
                if (settings.ifMode == CustomIf && settings.ifHz > 0) {
                    std::string cheap;
                    for (uint32_t r : mirisdr_source::cheapRates(static_cast<uint32_t>(settings.ifHz), oneConverter())) {
                        cheap += (cheap.empty() ? "" : ", ") + mirisdr_source::formatRate(r);
                    }
                    if (!cheap.empty()) { SmGui::Text(("Least CPU: " + cheap).c_str()); }
                }
            }
        }
        else {
            SmGui::Text(("Sample rate " + std::to_string(outputRate(settings)) + " S/s").c_str());
            startupEdits.clear();
        }
        if (settings.ifMode == CustomIf) {
            changed |= choose(label("IF"), settings.ifHz, ifChoices);
            changed |= choose(label("Low-IF converters"), settings.converters, converterChoices);
        }
        changed |= chooseIndex(label("USB transfer"), settings.transfer, transfers);
        changed |= chooseIndex(label("USB sample format"), settings.format, formats);
        changed |= chooseIndex(label("Decimation bypass"), settings.bypass, bypasses);
        changed |= SmGui::Checkbox(label("Swap I/Q").c_str(), &settings.swapIq);
        changed |= SmGui::Checkbox(label("Restore receiver ROM on stop").c_str(), &settings.romOnClose);
        if (busy) { SmGui::EndDisabled(); }
        if (!busy && customRate && settings.ifMode <= SdrplayZeroIf && !startupEdits.empty()) {
            const auto rateId = customRateId();
            if (startupEdits.ready(rateId.c_str())) {
                const auto rate = startupEdits.integer(rateId.c_str(), settings.sampleRate);
                if (rate && validCustomRate(*rate)) {
                    changed |= settings.sampleRate != *rate;
                    settings.sampleRate = *rate;
                    startupEdits.discard(rateId.c_str());
                }
            }
        }

        if (settings.ifMode == SdrplayZeroIf) {
            // The library fits sub-1.536 MHz requests to its narrowest zero-IF filter.
            int bw = settings.bandwidthHz ? std::max(settings.bandwidthHz, 1536000) : 0;
            if (choose(label("Bandwidth"), bw, zeroIfBandwidthChoices)) {
                settings.bandwidthHz = bw;
                changed = true;
            }
        }
        else if (settings.ifMode == CustomIf) {
            changed |= choose(label("Bandwidth"), settings.bandwidthHz, bandwidthChoices);
        }
        changed |= SmGui::InputFloat(label("PPM correction").c_str(), &settings.ppm, 0.01f, 0.1f, "%.2f");
        changed |= choose(label("DC removal"), settings.dcRemoval, dcChoices);
        changed |= rfMenu(duo);
        if (changed) {
            normalize(settings);
            if (device) {
                if (!retune(tunedFrequency)) { settings = previous; }
            }
            else if (outputRate(previous) != outputRate(settings)) { core::setInputSampleRate(outputRate(settings)); }
            if (previous.stageGain != settings.stageGain || previous.tuner != settings.tuner || previous.ifMode != settings.ifMode) {
                menuChanged = true;
            }
            saveSettings();
        }
        if (const int rate = acceptedRate.load(); rate > 0) {
            SmGui::Text(("Actual rate " + std::to_string(rate) + " S/s | IF "
                + std::to_string(chooseIf(settings, tunedFrequency)) + " Hz").c_str());
            SmGui::Text(("RF bandwidth " + std::to_string(rfState.bandwidth)
                + " Hz | Gain " + std::to_string(rfState.gain.total) + " dB").c_str());
            SmGui::Text(("USB " + usbFormat + " (" + std::to_string(usbBits) + " bits) | Lost samples "
                + std::to_string(missingSamples.load(std::memory_order_relaxed)) + " (USB), "
                + std::to_string(droppedSamples.load(std::memory_order_relaxed)) + " (DSP queue)").c_str());
            for (const auto& note : streamNotes) { SmGui::Text(note.c_str()); }
        }
        if (const char* text = playback.status()) { SmGui::Text(text); }
        if (!status.empty()) { SmGui::Text(status.c_str()); }
    }

    std::string name;
    bool enabled = true;
    bool menuChanged = false;
    bool customRate = true;
    SmGui::StartupEdits startupEdits;
    std::string startupError;
    bool streamFault = false;
    SourceManager::SourceHandler handler{};
    sources::PlaybackRequest playback;
    dsp::stream<dsp::complex_t> stream;
    std::vector<Receiver> receivers;
    int deviceId = 0;
    Settings settings;
    mirisdr_dev_t* device = nullptr;
    std::array<mirisdr_frontend_caps_t, 2> caps{};
    bool knownCaps = false;
    bool listed = false;
    StageRanges stages;
    std::array<int, 4> stageKey{};
    int tunerCount = 1;
    int activeTuner = 0;
    uint32_t tunedFrequency = defaultFrequency;
    uint32_t lastTuneRequest = defaultFrequency;
    mirisdr_tune_result_t rfState{};
    std::vector<std::string> streamNotes;
    std::string usbFormat;
    int usbBits = 0;
    std::string status;
    std::thread reader;
    std::thread writer;
    std::vector<IqBlock> queue;
    std::mutex outputMutex;
    std::mutex queueMutex;
    std::condition_variable queueReady;
    size_t queueHead = 0;
    size_t queueCount = 0;
    size_t queueOffset = 0;
    int streamTuner = -1;
    std::atomic<uint64_t> iqGeneration{0};
    std::atomic<uint32_t> requestedFrequency{defaultFrequency};
    std::atomic<uint32_t> acceptedRate{0};
    std::atomic<uint64_t> missingSamples{0};
    std::atomic<uint64_t> droppedSamples{0};
    std::atomic<bool> stopping{false};
    std::atomic<bool> received{false};
    std::atomic<bool> finished{true};
    int readResult = 0;
#ifdef __ANDROID__
    backend::UsbDeviceLease usb;
    bool rebooted = false;
    sources::PlaybackRequest::Clock::time_point openDeadline;
    int openGeneration = -1;
#endif
};

MOD_EXPORT void _INIT_() {
    config.setPath(core::args["root"].s() + "/mirisdr_config.json");
    config.load(json{{"device", ""}, {"devices", json::object()}});
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new MirisdrSourceModule(std::move(name));
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete static_cast<MirisdrSourceModule*>(instance);
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
