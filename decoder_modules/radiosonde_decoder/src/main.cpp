#include <core.h>
#include <config.h>
#include <gui/gui.h>
#include <gui/style.h>
#include <imgui.h>
#include <module.h>
#include <signal_path/signal_path.h>
#include <algorithm>
#include <vector>
#include "main.hpp"
#include "utils.hpp"

#define CONCAT(a, b)    ((std::string(a) + b).c_str())

#define SNAP_INTERVAL 1000
#define UNCAL_COLOR IM_COL32(255,234,0,255)
#define OUT_SAMPLE_RATE 48000

SDRPP_MOD_INFO {
    /* Name:            */ "radiosonde_decoder",
    /* Description:     */ "Radiosonde decoder for SDRIAK",
    /* Author:          */ "dbdexter-dev",
    /* Version:         */ 0, 10, 0,
    /* Max instances    */ -1
};

ConfigManager config;

namespace {
	std::vector<std::weak_ptr<SondeLog>> outputSessions;
}

RadiosondeDecoderModule::RadiosondeDecoderModule(std::string name)
{
	float bw;
	int typeToSelect = 0;
	std::string gpxPath, ptuPath;

	this->name = name;
	selectedType = -1;
	activeDecoder = NULL;

	{
		auto configAccess = config.edit();
		ConfigManager::EditSection inst = configAccess.section(name);
		inst.ensure("gpxPath", getTempFile("radiosonde.gpx"));
		inst.ensure("ptuPath", getTempFile("radiosonde_ptu.csv"));
		inst.ensure("sondeType", 0);
		inst.tryGet("gpxPath", gpxPath);
		inst.tryGet("ptuPath", ptuPath);
		inst.tryGet("sondeType", typeToSelect);
	}

	strncpy(gpxOutput.filename, gpxPath.c_str(), sizeof(gpxOutput.filename) - 1);
	strncpy(ptuOutput.filename, ptuPath.c_str(), sizeof(ptuOutput.filename) - 1);
	gpxOutput.committedFilename = gpxOutput.filename;
	ptuOutput.committedFilename = ptuOutput.filename;

	selectedType = std::clamp(typeToSelect, 0, IM_ARRAYSIZE(supportedTypes) - 1);
	bw = std::get<1>(supportedTypes[selectedType]);
	vfo = sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, 0, bw, bw, bw, bw, true);
	vfo->setSnapInterval(SNAP_INTERVAL);
	fmDemod.init(vfo->output, bw, bw / 2.0f, false);

	/* Resampler to 48kHz */
	resampler.init(&fmDemod.out, bw, OUT_SAMPLE_RATE);

	dfm09decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);
	c50decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);
	imet4decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);
	ims100decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);
	m10decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);
	mrzn1decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);
	rs41decoder.init(&resampler.out, OUT_SAMPLE_RATE, sondeDataHandler, this);

	fmDemod.start();
	resampler.start();
	activeDecoder = std::get<2>(supportedTypes[selectedType]);
	activeDecoder->start();

	outputSessions.erase(std::remove_if(outputSessions.begin(), outputSessions.end(),
		[](const auto& session) { return session.expired(); }), outputSessions.end());
	outputSessions.push_back(log);
	gui::menu.registerEntry(name, menuHandler, this, this);
}

RadiosondeDecoderModule::~RadiosondeDecoderModule()
{
	gui::menu.removeEntry(name);
	disable();
	log->retire();
}

void
RadiosondeDecoderModule::enable() {
	if (enabled) return;
	onTypeSelected(this, selectedType);
	enabled = true;
}

void
RadiosondeDecoderModule::disable() {
	if (!enabled) return;
	activeDecoder->stop();
	activeDecoder = nullptr;
	resampler.stop();
	fmDemod.stop();

	sigpath::vfoManager.deleteVFO(vfo);
	vfo = nullptr;

	++track;
	pendingTelemetry.clear();
	displayedTelemetry.reset();
	enabled = false;
}

bool
RadiosondeDecoderModule::isEnabled() {
	return enabled;
}

void
RadiosondeDecoderModule::postInit() {
}

/* Private methods {{{*/
void
RadiosondeDecoderModule::menuHandler(void *ctx)
{
	RadiosondeDecoderModule *_this = (RadiosondeDecoderModule*)ctx;
	const ImVec2 wh = ImGui::GetContentRegionAvail();
	const float width = wh.x;
	char time[64];
	bool gpxStatusChanged, ptuStatusChanged;

	if (!_this->enabled) style::beginDisabled();

	/* Type combobox {{{ */
	ImGui::LeftLabel("Type");
	ImGui::SetNextItemWidth(width - ImGui::GetCursorPosX());
	if (ImGui::BeginCombo(CONCAT("##_radiosonde_type_", _this->name), std::get<0>(_this->supportedTypes[_this->selectedType]))) {
		for (int i=0; i<IM_ARRAYSIZE(_this->supportedTypes); i++) {
			const char *curItem = std::get<0>(_this->supportedTypes[i]);
			bool selected = _this->selectedType == i;

			if (ImGui::Selectable(curItem, selected)) {
				onTypeSelected(ctx, i);
			}
			if (selected) {
				ImGui::SetItemDefaultFocus();
			}
		}
		ImGui::EndCombo();
	}
	/* }}} */
	_this->pendingTelemetry.tryTake(_this->displayedTelemetry);
	static const SondeFullData empty;
	const auto& lastData = _this->displayedTelemetry ? *_this->displayedTelemetry : empty;
	/* Sonde data display {{{ */
	ImGui::SetNextItemWidth(width);
	if (ImGui::BeginTable(CONCAT("##radiosonde_data_", _this->name), 2, ImGuiTableFlags_SizingFixedFit)) {
		ImGui::TableNextColumn();
		ImGui::Text("Serial no.");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%s", lastData.serial.c_str());
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Frame no.");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%d", lastData.seq);
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Onboard time");
		if (_this->enabled) {
			if (formatSondeUtc(time, sizeof(time), "%a %b %d %Y %H:%M:%S", lastData.time)) {
				ImGui::TableNextColumn();
				ImGui::Text("%s", time);
			}
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text(" ");

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Latitude");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%8.5f%c", fabs(lastData.lat), (lastData.lat >= 0 ? 'N' : 'S'));
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Longitude");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%8.5f%c", fabs(lastData.lon), (lastData.lon >= 0 ? 'E' : 'W'));
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Altitude");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%.1fm", lastData.alt);
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Speed");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%.1fm/s", lastData.spd);
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Heading");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%.0f°", lastData.hdg);
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Climb");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%.1fm/s", lastData.climb);
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text(" ");

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Temperature");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			if (!lastData.calibrated) ImGui::PushStyleColor(ImGuiCol_Text, UNCAL_COLOR);
			ImGui::Text("%.1f°C", lastData.temp);
			if (!lastData.calibrated) ImGui::PopStyleColor();
			if (!lastData.calibrated && ImGui::IsItemHovered()) {
				ImGui::SetTooltip("Calibration data not yet complete (%.0f%%).", lastData.calib_percent);
			}
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Humidity");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			if (!lastData.calibrated) ImGui::PushStyleColor(ImGuiCol_Text, UNCAL_COLOR);
			ImGui::Text("%.1f%%", lastData.rh);
			if (!lastData.calibrated) ImGui::PopStyleColor();
			if (!lastData.calibrated && ImGui::IsItemHovered()) {
				ImGui::SetTooltip("Calibration data not yet complete (%.0f%%).", lastData.calib_percent);
			}
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Dew point");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			if (!lastData.calibrated) ImGui::PushStyleColor(ImGuiCol_Text, UNCAL_COLOR);
			ImGui::Text("%.1f°C", lastData.dewpt);
			if (!lastData.calibrated) ImGui::PopStyleColor();
			if (!lastData.calibrated && ImGui::IsItemHovered()) {
				ImGui::SetTooltip("Calibration data not yet complete (%.0f%%).", lastData.calib_percent);
			}
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Pressure");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			if (!lastData.calibrated) ImGui::PushStyleColor(ImGuiCol_Text, UNCAL_COLOR);
			ImGui::Text("%.1fhPa", lastData.pressure);
			if (!lastData.calibrated) ImGui::PopStyleColor();
			if (!lastData.calibrated && ImGui::IsItemHovered()) {
				ImGui::SetTooltip("Calibration data not yet complete (%.0f%%).", lastData.calib_percent);
			}
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Text("Aux. data");
		if (_this->enabled) {
			ImGui::TableNextColumn();
			ImGui::Text("%s", lastData.auxData.c_str());
		}

		ImGui::EndTable();
	}
	/* }}} */
	auto& gpx = _this->gpxOutput;
	const bool wasGPXEnabled = gpx.enabled;
	gpxStatusChanged = ImGui::Checkbox(CONCAT("GPX track##_gpx_track_", _this->name), &gpx.enabled);
	ImGui::SameLine();
	ImGui::SetNextItemWidth(width - ImGui::GetCursorPosX());
	ImGui::InputText(CONCAT("##_gpx_fname_", _this->name), gpx.filename, sizeof(gpx.filename));
	gpxStatusChanged |= _this->enabled && ImGui::IsItemDeactivatedAfterEdit() && gpx.committedFilename != gpx.filename;
	if (gpxStatusChanged) _this->changeOutput(SondeLog::GPX, gpx, wasGPXEnabled);

	auto& ptu = _this->ptuOutput;
	const bool wasPTUEnabled = ptu.enabled;
	ptuStatusChanged = ImGui::Checkbox(CONCAT("Log data##_ptu_log_", _this->name), &ptu.enabled);
	ImGui::SameLine();
	ImGui::SetNextItemWidth(width - ImGui::GetCursorPosX());
	ImGui::InputText(CONCAT("##_ptu_fname_", _this->name), ptu.filename, sizeof(ptu.filename));
	ptuStatusChanged |= _this->enabled && ImGui::IsItemDeactivatedAfterEdit() && ptu.committedFilename != ptu.filename;
	if (ptuStatusChanged) _this->changeOutput(SondeLog::PTU, ptu, wasPTUEnabled);

	if (!_this->enabled) style::endDisabled();
}

void
RadiosondeDecoderModule::sondeDataHandler(SondeFullData *data, void *ctx)
{
	auto& self = *static_cast<RadiosondeDecoderModule*>(ctx);
	auto snapshot = std::make_shared<const SondeFullData>(*data);
	self.pendingTelemetry.publish(snapshot);
	self.log->append(std::move(snapshot), self.track);
}

void
RadiosondeDecoderModule::changeOutput(SondeLog::File file, LogOutput& output, bool previouslyEnabled)
{
	if (!output.enabled && !previouslyEnabled) {
		output.committedFilename = output.filename;
		return;
	}
	std::optional<std::string> path;
	if (output.enabled) path = output.filename;
	if (const auto request = log->setFile(file, std::move(path))) {
		output.request = request;
		outputTimer.start(gui::UiTimer::Clock::now() + OutputPollInterval);
		output.committedFilename = output.filename;
	} else {
		output.enabled = previouslyEnabled;
		flog::warn("Radiosonde file change queue is full");
	}
}

void
RadiosondeDecoderModule::pollOutput(SondeLog::File file, LogOutput& output, const char* configKey)
{
	if (!output.request) return;
	SondeLog::FileResult outcome;
	if (!log->tryTakeResult(file, outcome) || outcome.request != output.request) return;
	output.enabled = outcome.open;
	output.request = 0;
	if (outcome.open) {
		config.edit().section(name).set(configKey, outcome.path);
	}
}

void
RadiosondeDecoderModule::pollOutputs()
{
	pollOutput(SondeLog::GPX, gpxOutput, "gpxPath");
	pollOutput(SondeLog::PTU, ptuOutput, "ptuPath");
	if (gpxOutput.request || ptuOutput.request) {
		outputTimer.start(gui::UiTimer::Clock::now() + OutputPollInterval);
	}
}

void
RadiosondeDecoderModule::onTypeSelected(void *ctx, int selection)
{
	auto& self = *static_cast<RadiosondeDecoderModule*>(ctx);
	if (selection < 0 || selection >= IM_ARRAYSIZE(self.supportedTypes)) return;
	if (selection == self.selectedType && self.activeDecoder) return;

	if (self.activeDecoder) self.disable();
	auto* decoder = std::get<2>(self.supportedTypes[selection]);
	decoder->resetDecoder();
	self.selectedType = selection;
	config.edit().section(self.name).set("sondeType", selection);

	const float bw = std::get<1>(self.supportedTypes[selection]);
	self.vfo = sigpath::vfoManager.createVFO(self.name, ImGui::WaterfallVFO::REF_CENTER, 0, bw, bw, bw, bw, true);
	self.vfo->setSnapInterval(SNAP_INTERVAL);
	self.fmDemod.setInput(self.vfo->output);
	self.resampler.setInSamplerate(bw);
	self.fmDemod.out.flush();
	self.resampler.out.flush();

	self.fmDemod.start();
	self.resampler.start();
	self.activeDecoder = decoder;
	self.activeDecoder->start();
	self.enabled = true;
}
/* }}} */

/* Module exports {{{ */
MOD_EXPORT void _INIT_() {
    json def = json({});
    config.setPath(core::args["root"].s() + "/radiosonde_decoder_config.json");
    config.load(def);
    config.enableAutoSave();
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
	return new RadiosondeDecoderModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void *instance) {
	delete (RadiosondeDecoderModule*)instance;
}

MOD_EXPORT void _END_() {
    std::vector<std::shared_ptr<SondeLog>> sessions;
    for (auto& session : outputSessions) {
        if (auto log = session.lock()) {
            log->retire();
            sessions.push_back(std::move(log));
        }
    }
    for (auto& log : sessions) { log->waitRetired(); }
    config.shutdown();
}

/* }}} */
