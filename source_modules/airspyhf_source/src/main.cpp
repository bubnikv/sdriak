#include <utils/flog.h>
#include <module.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <gui/style.h>
#include <config.h>
#include <gui/smgui.h>
#include <airspyhf.h>
#include <gui/widgets/stepped_slider.h>

#include <array>
#include <cstdio>
#include <utility>

#ifdef __ANDROID__
#include <android_backend.h>
#endif

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "airspyhf_source",
    /* Description:     */ "Airspy HF+ source module for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ 1
};

ConfigManager config;

const char* AGG_MODES_STR = "Off\0Low\0High\0";

class AirspyHFSourceModule : public ModuleManager::Instance {
public:
    AirspyHFSourceModule(std::string name) {
        this->name = name;

        sampleRate = 768000.0;

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.uiTickHandler = uiTick;
        handler.stream = &stream;

        refresh();

        std::string devSerial = config.read().value("device", std::string());
        selectByString(devSerial);

        sigpath::sourceManager.registerSource("Airspy HF+", &handler, serverTick);
    }

    ~AirspyHFSourceModule() {
        stop(this);
        sigpath::sourceManager.unregisterSource("Airspy HF+");
    }

    void postInit() {}

    enum AGCMode {
        AGC_MODE_OFF,
        AGC_MODE_LOW,
        AGC_MODE_HIGG
    };

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

    void refresh() {
        devList.clear();
        devListTxt = "";

#ifndef __ANDROID__
        uint64_t serials[256];
        int n = airspyhf_list_devices(serials, 256);

        char buf[1024];
        for (int i = 0; i < n; i++) {
            sprintf(buf, "%016" PRIX64, serials[i]);
            devList.push_back(serials[i]);
            devListTxt += buf;
            devListTxt += '\0';
        }
#else
        // Check for device presence
        if (!backend::hasUsbDeviceAvailable(backend::AIRSPYHF_VIDPIDS)) { return; }

        // Get device info
        std::string fakeName = "Airspy HF+ USB";
        devList.push_back(0xDEADBEEF);
        devListTxt += fakeName;
        devListTxt += '\0';
#endif
    }

    void selectFirst() {
        devId = 0;
        if (devList.size() != 0) {
            selectBySerial(devList[0]);
            return;
        }
        clearDeviceSelection();
    }

    void selectByString(std::string serial) {
        char buf[1024];
        for (int i = 0; i < devList.size(); i++) {
            sprintf(buf, "%016" PRIX64, devList[i]);
            std::string str = buf;
            if (serial == str) {
                devId = i;
                selectBySerial(devList[i]);
                return;
            }
        }
        selectFirst();
    }

    void selectBySerial(uint64_t serial) {
        clearDeviceSelection();
#ifdef __ANDROID__
        backend::UsbDeviceLease usbHandle(backend::AIRSPYHF_VIDPIDS);
        if (!usbHandle.valid()) { return; }
#endif
        airspyhf_device_t* dev = nullptr;
#ifndef __ANDROID__
        int err = airspyhf_open_sn(&dev, serial);
#else
        int err = airspyhf_open_fd(&dev, usbHandle.fd());
#endif
        char serialText[17];
        std::snprintf(serialText, sizeof(serialText), "%016" PRIX64, serial);
        if (err != AIRSPYHF_SUCCESS) {
            flog::error("Could not open Airspy HF+ {} (error {})", serialText, err);
            return;
        }

        std::array<uint32_t, 256> sampleRates{};
        uint32_t rateCount = 0;
        const bool gotRates = airspyhf_get_samplerates(dev, &rateCount, 0) == AIRSPYHF_SUCCESS
            && rateCount > 0 && rateCount <= sampleRates.size()
            && airspyhf_get_samplerates(dev, sampleRates.data(), rateCount) == AIRSPYHF_SUCCESS;
        airspyhf_close(dev);
        if (!gotRates) {
            flog::error("Could not read sample rates from Airspy HF+ {}", serialText);
            return;
        }

        selectedSerial = serial;
        selectedSerStr = serialText;
        sampleRateList.assign(sampleRates.begin(), sampleRates.begin() + rateCount);
        for (uint32_t rate : sampleRateList) {
            sampleRateListTxt += (rate % 1000 == 0) ? std::to_string(rate / 1000) + " kS/s"
                                                   : std::to_string(rate) + " S/s";
            sampleRateListTxt += '\0';
        }

        // Load config here
        {
            auto configAccess = config.edit();
            ConfigManager::EditSection dev = configAccess.section("devices", selectedSerStr);

            // Seed whatever this device is missing, which for a device never seen
            // before is the whole block.
            dev.ensure("sampleRate", 768000);
            dev.ensure("agcMode", 0);
            dev.ensure("lna", false);
            dev.ensure("attenuation", 0);

            // Load sample rate
            srId = 0;
            sampleRate = sampleRateList[0];
            int selectedSr = 0;
            if (dev.tryGet("sampleRate", selectedSr)) {
                for (int i = 0; i < sampleRateList.size(); i++) {
                    if (sampleRateList[i] == selectedSr) {
                        srId = i;
                        sampleRate = selectedSr;
                        break;
                    }
                }
            }

            // Load Gains
            dev.tryGet("agcMode", agcMode);
            dev.tryGet("lna", hfLNA);
            dev.tryGet("attenuation", atten);
        }
    }

private:
    void clearDeviceSelection() {
        selectedSerial = 0;
        selectedSerStr.clear();
        sampleRateList.clear();
        sampleRateListTxt.clear();
        srId = 0;
    }

#ifdef __ANDROID__
    void refreshAndroidSelection() {
        refresh();
        std::string devSerial = config.read().value("device", std::string());
        selectByString(devSerial);
        core::setInputSampleRate(sampleRate);
        lastAndroidUsbHotplugGeneration = backend::usbHotplugGeneration.load(std::memory_order_relaxed);
    }

    void refreshAndroidSelectionIfNeeded() {
        if (running) {
            return;
        }

        int generation = backend::usbHotplugGeneration.load(std::memory_order_relaxed);
        if (generation == lastAndroidUsbHotplugGeneration) {
            return;
        }

        refreshAndroidSelection();
    }
#endif

    static void menuSelected(void* ctx) {
        AirspyHFSourceModule* _this = (AirspyHFSourceModule*)ctx;
        core::setInputSampleRate(_this->sampleRate);
        // AirspyHF+ / HF+ Discovery tune 0-31 MHz and 64-260 MHz (mfr spec).
        // freqSelect only supports one contiguous window, so we clamp the
        // outer envelope; the 31-64 MHz gap cannot be excluded here. The
        // manager shifts this by the tuning offset for up/down-converters.
        sigpath::sourceManager.setTuningLimits(0.0, 260000000.0); // 0 - 260 MHz
        flog::info("AirspyHFSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        AirspyHFSourceModule* _this = (AirspyHFSourceModule*)ctx;
        sigpath::sourceManager.clearTuningLimits();
        flog::info("AirspyHFSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        auto& source = *static_cast<AirspyHFSourceModule*>(ctx);
        if (source.running) { return; }
        source.startupError.clear();
#ifdef __ANDROID__
        source.refreshAndroidSelectionIfNeeded();
#endif
        if (source.selectedSerial == 0) {
            source.failStartup("Select an Airspy HF+ receiver before starting");
            return;
        }

#ifndef __ANDROID__
        int err = airspyhf_open_sn(&source.openDev, source.selectedSerial);
#else
        if (!source.androidUsbHandle.acquire(backend::AIRSPYHF_VIDPIDS)) {
            source.failStartup("Could not access the Airspy HF+ USB device");
            return;
        }
        int err = airspyhf_open_fd(&source.openDev, source.androidUsbHandle.fd());
#endif
        if (err != AIRSPYHF_SUCCESS) {
            source.failStartup("Could not open Airspy HF+ " + source.selectedSerStr + " (error " + std::to_string(err) + ")");
            return;
        }

        const uint32_t rate = source.sampleRateList[source.srId];
        err = airspyhf_set_samplerate(source.openDev, rate);
        if (err != AIRSPYHF_SUCCESS) {
            source.failStartup("Could not set Airspy HF+ sample rate to " + std::to_string(rate) + " S/s (error " + std::to_string(err) + ")");
            return;
        }
        airspyhf_set_freq(source.openDev, source.freq);
        airspyhf_set_hf_agc(source.openDev, (source.agcMode != 0));
        if (source.agcMode > 0) {
            airspyhf_set_hf_agc_threshold(source.openDev, source.agcMode - 1);
        }
        airspyhf_set_hf_att(source.openDev, source.atten / 6.0f);
        airspyhf_set_hf_lna(source.openDev, source.hfLNA);

        err = airspyhf_start(source.openDev, callback, &source);
        if (err != AIRSPYHF_SUCCESS) {
            source.failStartup("Could not start Airspy HF+ streaming (error " + std::to_string(err) + ")");
            return;
        }

        source.running = true;
        flog::info("AirspyHFSourceModule '{0}': Start!", source.name);
    }

    void closeDevice() {
        if (openDev) {
            stream.stopWriter();
            airspyhf_close(openDev);
            openDev = nullptr;
            stream.clearWriteStop();
        }
#ifdef __ANDROID__
        androidUsbHandle.reset();
#endif
    }

    void failStartup(std::string reason) {
        closeDevice();
        flog::error("{}", reason);
        startupError = std::move(reason);
        // The Play handler is still on the stack. Report failure on the next
        // source tick so the caller cannot overwrite it with a playing state.
        if (!core::args["server"].b()) { gui::mainWindow.deferPlaybackStart(); }
    }

    static void uiTick(void* ctx) {
        auto& source = *static_cast<AirspyHFSourceModule*>(ctx);
        if (!source.startupError.empty()) {
            gui::mainWindow.reportPlaybackFailure(std::exchange(source.startupError, {}));
        }
    }

    static SourceManager::ServerUpdate serverTick(void* ctx) {
        auto& source = *static_cast<AirspyHFSourceModule*>(ctx);
        return {std::exchange(source.startupError, {})};
    }

    static void stop(void* ctx) {
        auto& source = *static_cast<AirspyHFSourceModule*>(ctx);
        source.startupError.clear();
        if (!source.running) { return; }
        source.running = false;
        source.closeDevice();
        flog::info("AirspyHFSourceModule '{0}': Stop!", source.name);
    }

    static void tune(double freq, void* ctx) {
        AirspyHFSourceModule* _this = (AirspyHFSourceModule*)ctx;
        if (_this->running) {
            airspyhf_set_freq(_this->openDev, freq);
        }
        _this->freq = freq;
        flog::info("AirspyHFSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        AirspyHFSourceModule* _this = (AirspyHFSourceModule*)ctx;

#ifdef __ANDROID__
        _this->refreshAndroidSelectionIfNeeded();
#endif
        if (_this->running) { SmGui::BeginDisabled(); }

        SmGui::FillWidth();
        SmGui::ForceSync();
        int deviceId = _this->devId;
        if (SmGui::Combo(CONCAT("##_airspyhf_dev_sel_", _this->name), &deviceId, _this->devListTxt.c_str())
            && deviceId >= 0 && static_cast<size_t>(deviceId) < _this->devList.size()) {
            _this->devId = deviceId;
            _this->selectBySerial(_this->devList[deviceId]);
            core::setInputSampleRate(_this->sampleRate);
            if (_this->selectedSerStr != "") {
                config.edit().set("device", _this->selectedSerStr);
            }
        }

        int rateId = _this->srId;
        if (SmGui::Combo(CONCAT("##_airspyhf_sr_sel_", _this->name), &rateId, _this->sampleRateListTxt.c_str())
            && rateId >= 0 && static_cast<size_t>(rateId) < _this->sampleRateList.size()) {
            _this->srId = rateId;
            _this->sampleRate = _this->sampleRateList[rateId];
            core::setInputSampleRate(_this->sampleRate);
            if (_this->selectedSerStr != "") {
                config.edit().section("devices", _this->selectedSerStr).set("sampleRate", _this->sampleRate);
            }
        }

        SmGui::SameLine();
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (SmGui::Button(CONCAT("Refresh##_airspyhf_refr_", _this->name))) {
#ifdef __ANDROID__
            _this->refreshAndroidSelection();
#else
            _this->refresh();
            std::string devSerial = config.read().value("device", std::string());
            _this->selectByString(devSerial);
            core::setInputSampleRate(_this->sampleRate);
#endif
        }

        if (_this->running) { SmGui::EndDisabled(); }

        SmGui::LeftLabel("AGC Mode");
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_airspyhf_agc_", _this->name), &_this->agcMode, AGG_MODES_STR)) {
            if (_this->running) {
                airspyhf_set_hf_agc(_this->openDev, (_this->agcMode != 0));
                if (_this->agcMode > 0) {
                    airspyhf_set_hf_agc_threshold(_this->openDev, _this->agcMode - 1);
                }
            }
            if (_this->selectedSerStr != "") {
                config.edit().section("devices", _this->selectedSerStr).set("agcMode", _this->agcMode);
            }
        }

        SmGui::LeftLabel("Attenuation");
        SmGui::FillWidth();
        if (SmGui::SliderFloatWithSteps(CONCAT("##_airspyhf_attn_", _this->name), &_this->atten, 0, 48, 6, SmGui::FMT_STR_FLOAT_DB_NO_DECIMAL)) {
            if (_this->running) {
                airspyhf_set_hf_att(_this->openDev, _this->atten / 6.0f);
            }
            if (_this->selectedSerStr != "") {
                config.edit().section("devices", _this->selectedSerStr).set("attenuation", _this->atten);
            }
        }

        if (SmGui::Checkbox(CONCAT("HF LNA##_airspyhf_lna_", _this->name), &_this->hfLNA)) {
            if (_this->running) {
                airspyhf_set_hf_lna(_this->openDev, _this->hfLNA);
            }
            if (_this->selectedSerStr != "") {
                config.edit().section("devices", _this->selectedSerStr).set("lna", _this->hfLNA);
            }
        }
    }

    static int callback(airspyhf_transfer_t* transfer) {
        AirspyHFSourceModule* _this = (AirspyHFSourceModule*)transfer->ctx;
        memcpy(_this->stream.writeBuf, transfer->samples, transfer->sample_count * sizeof(dsp::complex_t));
        if (!_this->stream.swap(transfer->sample_count)) { return -1; }
        return 0;
    }

    std::string name;
    airspyhf_device_t* openDev = nullptr;
    bool enabled = true;
    dsp::stream<dsp::complex_t> stream;
    double sampleRate;
    SourceManager::SourceHandler handler;
    bool running = false;
    std::string startupError;
    double freq = 0.0;
    uint64_t selectedSerial = 0;
    int devId = 0;
    int srId = 0;
    int agcMode = AGC_MODE_OFF;
    bool hfLNA = false;
    float atten = 0.0f;
    std::string selectedSerStr = "";

#ifdef __ANDROID__
    backend::UsbDeviceLease androidUsbHandle;
    int lastAndroidUsbHotplugGeneration = 0;
#endif

    std::vector<uint64_t> devList;
    std::string devListTxt;
    std::vector<uint32_t> sampleRateList;
    std::string sampleRateListTxt;
};

MOD_EXPORT void _INIT_() {
    json def = json({});
    def["devices"] = json({});
    def["device"] = "";
    config.setPath(core::args["root"].s() + "/airspyhf_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new AirspyHFSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(ModuleManager::Instance* instance) {
    delete (AirspyHFSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
