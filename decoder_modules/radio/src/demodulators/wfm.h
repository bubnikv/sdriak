#pragma once
#include "../demod.h"
#include <dsp/sink/handler_sink.h>
#include <dsp/demod/broadcast_fm.h>
#include "../rds_demod.h"
#include <gui/widgets/symbol_diagram.h>
#include <fstream>
#include <rds.h>

namespace demod {
    enum RDSRegion {
        RDS_REGION_EUROPE,
        RDS_REGION_NORTH_AMERICA
    };

    class WFM : public Demodulator {
    public:
        WFM() : diag(0.5, 4096)  {}

        WFM(std::string name, ConfigManager* config, dsp::stream<dsp::complex_t>* input, double bandwidth, double audioSR) : diag(0.5, 4096) {
            init(name, config, input, bandwidth, audioSR);
        }

        ~WFM() {
            stop();
            gui::waterfall.onFFTRedraw.unbindHandler(&fftRedrawHandler);
        }

        void init(std::string name, ConfigManager* config, dsp::stream<dsp::complex_t>* input, double bandwidth, double audioSR) {
            this->name = name;
            _config = config;

            // Define RDS regions
            rdsRegions.define("eu", "Europe", RDS_REGION_EUROPE);
            rdsRegions.define("na", "North America", RDS_REGION_NORTH_AMERICA);

            // Register FFT draw handler
            fftRedrawHandler.handler = fftRedraw;
            fftRedrawHandler.ctx = this;
            gui::waterfall.onFFTRedraw.bindHandler(&fftRedrawHandler);

            // Default
            std::string rdsRegionStr = "eu";

            // Load config
            nlohmann::json cfg = loadSection();
            loadConf(cfg, "stereo", _stereo);
            loadConf(cfg, "lowPass", _lowPass);
            loadConf(cfg, "rds", _rds);
            loadConf(cfg, "rdsIncremental", _rdsIncremental);
            loadConf(cfg, "rdsInfo", _rdsInfo);
            loadConf(cfg, "rdsRegion", rdsRegionStr);

            // Load RDS region
            if (rdsRegions.keyExists(rdsRegionStr)) {
                rdsRegionId = rdsRegions.keyId(rdsRegionStr);
                rdsRegion = rdsRegions.value(rdsRegionId);
            }
            else {
                rdsRegion = RDS_REGION_EUROPE;
                rdsRegionId = rdsRegions.valueId(rdsRegion);
            }

            // Init DSP
            demod.init(input, bandwidth / 2.0f, getIFSampleRate(), _stereo, _lowPass, _rds);
            // Everything past demod.rdsOut runs at BroadcastFM::RDS_SAMPLERATE,
            // 1/50 of the IF rate. Size it for that rather than for a full
            // block: it is otherwise the largest single consumer of memory in
            // the WFM chain, for the slowest branch in it.
            // [RATE-SIZED] The bound crosses a module boundary here: it is
            // computed inside BroadcastFM from its RDS decimation ratio and
            // sizes every buffer and stream in RDSDemod. see doc/design/buffer-size-requirements.md §6.1
            rdsDemod.init(&demod.rdsOut, _rdsInfo, demod.getRDSMaxBlock());
            hs.init(&rdsDemod.out, rdsHandler, this);
            // Sliding 4096-symbol window, refreshed every ~39 symbols (30 fps
            // at 1187.5 baud). Fed inline by rdsDemod, no thread of its own.
            rdsDemod.softTap.init(4096, 1187 / 30, _diagHandler, this);

            // Init RDS display
            diag.lines.push_back(-0.8);
            diag.lines.push_back(0.8);
        }

        void start() {
            demod.start();
            rdsDemod.start();
            hs.start();
        }

        void stop() {
            demod.stop();
            rdsDemod.stop();
            hs.stop();
            rdsDecode.reset();
            displayedMetadata = {};
            metadataFrame = -1;
            diag.clear();
        }

        void showMenu() {
            if (ImGui::Checkbox(("Low Pass##_radio_wfm_lowpass_" + name).c_str(), &_lowPass)) {
                demod.setLowPass(_lowPass);
                saveConf("lowPass", _lowPass);
            }
            if (ImGui::Checkbox(("Stereo##_radio_wfm_stereo_" + name).c_str(), &_stereo)) {
                setStereo(_stereo);
                saveConf("stereo", _stereo);
            }
            if (ImGui::Checkbox(("Decode RDS##_radio_wfm_rds_" + name).c_str(), &_rds)) {
                demod.setRDSOut(_rds);
                saveConf("rds", _rds);
            }

            // TODO: This might break when the entire radio module is disabled
            if (!_rds) { ImGui::BeginDisabled(); }
            if (ImGui::Checkbox(("RDS Incremental Update##_radio_wfm_rds_inc_" + name).c_str(), &_rdsIncremental)) {
                saveConf("rdsIncremental", _rdsIncremental);
            }
            if (ImGui::Checkbox(("Advanced RDS Info##_radio_wfm_rds_info_" + name).c_str(), &_rdsInfo)) {
                setAdvancedRds(_rdsInfo);
                saveConf("rdsInfo", _rdsInfo);
            }
            ImGui::SameLine();
            ImGui::FillWidth();
            if (ImGui::Combo(("##_radio_wfm_rds_region_" + name).c_str(), &rdsRegionId, rdsRegions.txt)) {
                rdsRegion = rdsRegions.value(rdsRegionId);
                saveConf("rdsRegion", rdsRegions.key(rdsRegionId));
            }
            if (!_rds) { ImGui::EndDisabled(); }

            float menuWidth = ImGui::GetContentRegionAvail().x;

            if (_rds && _rdsInfo) {
                updateMetadata();
                const auto& data = displayedMetadata;
                if (ImGui::BeginTable(("##radio_wfm_rds_info_tbl_" + name).c_str(), 2,
                                      ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders)) {
                    const auto row = [](const char* label) {
                        ImGui::TableNextRow();
                        ImGui::TableSetColumnIndex(0);
                        ImGui::TextUnformatted(label);
                        ImGui::TableSetColumnIndex(1);
                    };
                    const bool northAmerica = rdsRegion == RDS_REGION_NORTH_AMERICA;
                    const bool identityValid = rds::Metadata::fresh(data.identityUpdated, metadataTime);
                    row("PI Code");
                    if (identityValid && northAmerica) { ImGui::Text("0x%04X (%s)", data.piCode, data.callsign.c_str()); }
                    else if (identityValid) { ImGui::Text("0x%04X", data.piCode); }
                    else { ImGui::TextUnformatted(northAmerica ? "0x---- (----)" : "0x----"); }

                    row("Country Code");
                    if (identityValid) { ImGui::Text("%d", data.countryCode); }
                    else { ImGui::TextUnformatted("--"); }

                    row("Program Coverage");
                    if (identityValid) { ImGui::Text("%s (%d)", rds::AREA_COVERAGE_TO_STR[data.programCoverage], data.programCoverage); }
                    else { ImGui::TextUnformatted("------- (--)"); }

                    row("Reference Number");
                    if (identityValid) { ImGui::Text("%d", data.programRefNumber); }
                    else { ImGui::TextUnformatted("--"); }

                    row("Program Type");
                    if (rds::Metadata::fresh(data.typeUpdated, metadataTime)) {
                        auto names = northAmerica ? rds::PROGRAM_TYPE_US_TO_STR : rds::PROGRAM_TYPE_EU_TO_STR;
                        ImGui::Text("%s (%d)", names[data.programType], data.programType);
                    } else { ImGui::TextUnformatted("------- (--)"); }

                    row("Music");
                    if (rds::Metadata::fresh(data.basicUpdated, metadataTime)) { ImGui::TextUnformatted(data.music ? "Yes" : "No"); }
                    else { ImGui::TextUnformatted("---"); }
                    ImGui::EndTable();
                }

                ImGui::SetNextItemWidth(menuWidth);
                diag.draw();
            }
        }

        void setBandwidth(double bandwidth) {
            demod.setDeviation(bandwidth / 2.0f);
        }

        void setInput(dsp::stream<dsp::complex_t>* input) {
            demod.setInput(input);
        }

        void AFSampRateChanged(double newSR) {}

        // ============= INFO =============

        const char* getName() { return radioModeName(RADIO_IFACE_MODE_WFM); }
        double getIFSampleRate() { return 250000.0; }
        double getAFSampleRate() { return getIFSampleRate(); }
        double getDefaultBandwidth() { return 150000.0; }
        double getMinBandwidth() { return 50000.0; }
        double getMaxBandwidth() { return getIFSampleRate(); }
        bool getBandwidthLocked() { return false; }
        double getDefaultSnapInterval() { return 100000.0; }
        int getVFOReference() { return ImGui::WaterfallVFO::REF_CENTER; }
        bool getDeempAllowed() { return true; }
        bool getPostProcEnabled() { return true; }
        int getDefaultDeemphasisMode() { return DEEMP_MODE_50US; }
        bool getFMIFNRAllowed() { return true; }
        bool getNBAllowed() { return false; }
        bool getHighPassAllowed() { return true; }
        bool getSquelchAllowed() { return true; }
        dsp::stream<dsp::stereo_t>* getOutput() { return &demod.out; }

        // ============= DEDICATED FUNCTIONS =============

        void setStereo(bool stereo) {
            _stereo = stereo;
            demod.setStereo(_stereo);
        }

        void setAdvancedRds(bool enabled) {
            rdsDemod.setSoftEnabled(enabled);
            _rdsInfo = enabled;
        }

    private:
        void updateMetadata() {
            const int frame = ImGui::GetFrameCount();
            if (metadataFrame == frame) { return; }
            rdsDecode.takeMetadata(displayedMetadata);
            metadataTime = rds::Metadata::Clock::now();
            metadataFrame = frame;
        }

        static void rdsHandler(uint8_t* data, int count, void* ctx) {
            WFM* _this = (WFM*)ctx;
            _this->rdsDecode.process(data, count);
        }

        // Runs on the RDS demodulator's thread.
        static void _diagHandler(const float* data, int count, void* ctx) {
            WFM* _this = (WFM*)ctx;
            _this->diag.tryWrite(data, count);
        }

        static void fftRedraw(ImGui::WaterFall::FFTRedrawArgs args, void* ctx) {
            WFM* _this = (WFM*)ctx;
            if (!_this->_rds) { return; }

            _this->updateMetadata();
            const auto& data = _this->displayedMetadata;
            const bool hasService = rds::Metadata::fresh(data.basicUpdated, _this->metadataTime);
            const bool hasText = rds::Metadata::fresh(data.textUpdated, _this->metadataTime);
            if (!hasService && !hasText) { return; }

            const auto& service = _this->_rdsIncremental ? data.programServiceName : data.programServiceNameFullUpdate;
            const auto& text = _this->_rdsIncremental ? data.radioText : data.radioTextFullUpdate;
            char buf[512];
            if (hasService && hasText) { snprintf(buf, sizeof(buf), "RDS: %s - %s", service.c_str(), text.c_str()); }
            else { snprintf(buf, sizeof(buf), "RDS: %s", hasService ? service.c_str() : text.c_str()); }

            // Calculate paddings
            ImVec2 min = args.min;
            min.x += 5.0f * style::uiScale;
            min.y += 5.0f * style::uiScale;
            ImVec2 tmin = min;
            tmin.x += 5.0f * style::uiScale;
            tmin.y += 5.0f * style::uiScale;
            ImVec2 tmax = ImGui::CalcTextSize(buf);
            tmax.x += tmin.x;
            tmax.y += tmin.y;
            ImVec2 max = tmax;
            max.x += 5.0f * style::uiScale;
            max.y += 5.0f * style::uiScale;

            // Draw back drop
            args.window->DrawList->AddRectFilled(min, max, IM_COL32(0, 0, 0, 128));

            // Draw text
            args.window->DrawList->AddText(tmin, IM_COL32(255, 255, 0, 255), buf);
        }

        dsp::demod::BroadcastFM demod;
        RDSDemod rdsDemod;
        dsp::sink::Handler<uint8_t> hs;
        EventHandler<ImGui::WaterFall::FFTRedrawArgs> fftRedrawHandler;

        ImGui::SymbolDiagram diag;

        rds::Decoder rdsDecode;
        rds::Metadata displayedMetadata;
        rds::Metadata::Clock::time_point metadataTime{};
        int metadataFrame = -1;

        bool _stereo = false;
        bool _lowPass = true;
        bool _rds = false;
        bool _rdsInfo = false;
        bool _rdsIncremental = true;
        float muGain = 0.01;
        float omegaGain = (0.01*0.01)/4.0;

        int rdsRegionId = 0;
        RDSRegion rdsRegion = RDS_REGION_EUROPE;

        OptionList<std::string, RDSRegion> rdsRegions;
    };
}
