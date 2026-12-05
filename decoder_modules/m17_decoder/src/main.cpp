#include <imgui.h>
#include <config.h>
#include <core.h>
#include <gui/style.h>
#include <gui/gui.h>
#include <signal_path/signal_path.h>
#include <module.h>
#include <filesystem>
#include <dsp/stream.h>
#include <dsp/multirate/rational_resampler.h>
#include <dsp/sink/handler_sink.h>
#include <gui/widgets/folder_select.h>
#include <gui/widgets/symbol_diagram.h>
#include <utils/latest_value.h>
#include <m17dsp.h>
#include <fstream>
#include <chrono>

#define CONCAT(a, b) ((std::string(a) + b).c_str())

SDRPP_MOD_INFO{
    /* Name:            */ "m17_decoder",
    /* Description:     */ "M17 Digital Voice Decoder for SDRIAK",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ -1
};

ConfigManager config;

#define INPUT_SAMPLE_RATE 14400

class M17DecoderModule : public ModuleManager::Instance {
public:
    M17DecoderModule(std::string name) : diag(0.6, 480) {
        this->name = name;

        // Load config
        {
            auto configAccess = config.edit();
            ConfigManager::EditSection inst = configAccess.section(name);
            inst.ensure("showLines", false);
            inst.tryGet("showLines", showLines);
        }
        if (showLines) {
            diag.lines.push_back(-1.0);
            diag.lines.push_back(-1.0/3.0);
            diag.lines.push_back(1.0/3.0);
            diag.lines.push_back(1.0);
        }


        // Initialize VFO
        vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, 0, 9600, INPUT_SAMPLE_RATE, 9600, 9600, true);
        vfo->setSnapInterval(250);

        // Initialize DSP here
        decoder.init(vfo->output, INPUT_SAMPLE_RATE, lsfHandler, this);
        resamp.init(decoder.out, 8000, audioSampRate);
        // Contiguous 480-symbol frames (10 per second at 4800 baud), fed
        // inline by the slicer.
        decoder.diagTap->init(480, 480, _diagHandler, this);

        // Start DSO Here
        decoder.start();
        resamp.start();

        // Setup audio stream
        srChangeHandler.ctx = this;
        srChangeHandler.handler = sampleRateChangeHandler;
        stream.init(&resamp.out, &srChangeHandler, audioSampRate);
        sigpath::sinkManager.registerStream(name, &stream);

        stream.start();

        gui::menu.registerEntry(name, menuHandler, this, this);
    }

    ~M17DecoderModule() {
        gui::menu.removeEntry(name);
        // Stop DSP Here
        stream.stop();
        if (enabled) {
            decoder.stop();
            resamp.stop();
            sigpath::vfoManager.deleteVFO(vfo);
        }

        sigpath::sinkManager.unregisterStream(name);
    }

    void postInit() {}

    void enable() {
        double bw = gui::waterfall.getBandwidth();
        vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, std::clamp<double>(0, -bw / 2.0, bw / 2.0), 9600, INPUT_SAMPLE_RATE, 9600, 9600, true);
        vfo->setSnapInterval(250);

        // Set Input of demod here
        decoder.setInput(vfo->output);

        // Start DSP here
        decoder.start();
        resamp.start();

        enabled = true;
    }

    void disable() {
        // Stop DSP here
        decoder.stop();
        resamp.stop();
        decoder.resetReception();
        pendingLink.clear();
        displayedLink = {};
        diag.clear();

        sigpath::vfoManager.deleteVFO(vfo);
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    using Clock = std::chrono::steady_clock;

    struct LinkStatus {
        M17LSF lsf{};
        Clock::time_point updated{};
    };

    static void menuHandler(void* ctx) {
        M17DecoderModule* _this = (M17DecoderModule*)ctx;

        float menuWidth = ImGui::GetContentRegionAvail().x;

        if (!_this->enabled) { style::beginDisabled(); }

        ImGui::SetNextItemWidth(menuWidth);
        _this->diag.draw();

        _this->pendingLink.tryTake(_this->displayedLink);
        const auto& link = _this->displayedLink;
        const auto& lsf = link.lsf;
        const bool valid = lsf.valid && Clock::now() - link.updated <= std::chrono::seconds(1);

        if (ImGui::BeginTable(CONCAT("##m17_info_tbl_", _this->name), 2,
                              ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders)) {
            const auto row = [](const char* name) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(name);
                ImGui::TableSetColumnIndex(1);
            };
            row("Source");
            ImGui::TextUnformatted(valid ? lsf.src.c_str() : "--");
            row("Destination");
            ImGui::TextUnformatted(valid ? lsf.dst.c_str() : "--");
            row("Data Type");
            ImGui::TextUnformatted(valid ? M17DataTypesTxt[lsf.dataType] : "--");
            row("Encryption");
            if (valid) { ImGui::Text("%s (Subtype %d)", M17EncryptionTypesTxt[lsf.encryptionType], lsf.encryptionSubType); }
            else { ImGui::TextUnformatted("-- (Subtype --)"); }
            row("CAN");
            if (valid) { ImGui::Text("%d", lsf.channelAccessNum); }
            else { ImGui::TextUnformatted("--"); }
            ImGui::EndTable();
        }

        if (ImGui::Checkbox(CONCAT("Show Reference Lines##m17_showlines_", _this->name), &_this->showLines)) {
            if (_this->showLines) {
                _this->diag.lines.push_back(-1.0);
                _this->diag.lines.push_back(-1.0/3.0);
                _this->diag.lines.push_back(1.0/3.0);
                _this->diag.lines.push_back(1.0);
            }
            else {
                _this->diag.lines.clear();
            }
            config.edit().section(_this->name).set("showLines", _this->showLines);
        }

        ImGui::TextUnformatted("Status:");
        ImGui::SameLine();
        if (_this->decoder.isReceiving()) {
            ImGui::TextColored(ImVec4(0.0, 1.0, 0.0, 1.0), "Receiving");
        }
        else {
            ImGui::TextUnformatted("Idle");
        }

        if (!_this->enabled) { style::endDisabled(); }
    }

    // Runs on the slicer's thread.
    static void _diagHandler(const float* data, int count, void* ctx) {
        M17DecoderModule* _this = (M17DecoderModule*)ctx;
        _this->diag.tryWrite(data, count);
    }

    static void sampleRateChangeHandler(float sampleRate, void* ctx) {
        M17DecoderModule* _this = (M17DecoderModule*)ctx;
        // TODO: If too slow, change all demods here and not when setting
        _this->audioSampRate = sampleRate;
        dsp::block::TempStop guard(&_this->resamp);
        _this->resamp.setOutSamplerate(sampleRate);
    }

    static void lsfHandler(M17LSF& lsf, void* ctx) {
        M17DecoderModule* _this = (M17DecoderModule*)ctx;
        _this->pendingLink.publish({lsf, Clock::now()});
    }

    std::string name;
    bool enabled = true;

    // DSP Chain
    VFOManager::VFO* vfo;

    dsp::M17Decoder decoder;

    dsp::multirate::RationalResamplerBlock<dsp::stereo_t> resamp;

    ImGui::SymbolDiagram diag;

    double audioSampRate = 48000;
    EventHandler<float> srChangeHandler;
    SinkManager::Stream stream;

    bool showLines = false;

    LatestValue<LinkStatus> pendingLink;
    LinkStatus displayedLink;
};

MOD_EXPORT void _INIT_() {
    // Create default recording directory
    json def = json({});
    config.setPath(core::args["root"].s() + "/m17_decoder_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new M17DecoderModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (M17DecoderModule*)instance;
}

MOD_EXPORT void _END_() {
    config.shutdown();
}
