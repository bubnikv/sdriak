#pragma once

#include "dsp/block.h"
#include <module.h>
#include <dsp/multirate/polyphase_resampler.h>
#include <dsp/demod/fm.h>
#include <dsp/window/blackman.h>
#include <signal_path/signal_path.h>
#include "decode/decoder.hpp"
#include "sonde_log.h"
#include <gui/ui_timer.h>
#include <chrono>

/* Display name, bandwidth, decoder */
typedef std::tuple<const char*, float, radiosonde::DecoderBlock*> sondespec_t;

class RadiosondeDecoderModule : public ModuleManager::Instance {
public:
	RadiosondeDecoderModule(std::string name);
	~RadiosondeDecoderModule();

	void postInit() override;
	void enable() override;
	void disable() override;
	bool isEnabled() override;

private:
	std::string name;
	bool enabled = true;
	struct LogOutput {
		bool enabled = false;
		char filename[2048]{};
		std::string committedFilename;
		uint64_t request = 0;
	};
	LogOutput gpxOutput, ptuOutput;
	VFOManager::VFO *vfo;
	dsp::demod::FM<float> fmDemod;
	dsp::multirate::RationalResamplerBlock<float> resampler;

	radiosonde::Decoder<RS41Decoder, rs41_decoder_init, rs41_decoder_deinit, rs41_decode> rs41decoder;
	radiosonde::Decoder<DFM09Decoder, dfm09_decoder_init, dfm09_decoder_deinit, dfm09_decode> dfm09decoder;
	radiosonde::Decoder<IMS100Decoder, ims100_decoder_init, ims100_decoder_deinit, ims100_decode> ims100decoder;
	radiosonde::Decoder<M10Decoder, m10_decoder_init, m10_decoder_deinit, m10_decode> m10decoder;
	radiosonde::Decoder<IMET4Decoder, imet4_decoder_init, imet4_decoder_deinit, imet4_decode> imet4decoder;
	radiosonde::Decoder<C50Decoder, c50_decoder_init, c50_decoder_deinit, c50_decode> c50decoder;
	radiosonde::Decoder<MRZN1Decoder, mrzn1_decoder_init, mrzn1_decoder_deinit, mrzn1_decode> mrzn1decoder;

	const sondespec_t supportedTypes[7] = {
		sondespec_t("RS41", 1e4, &rs41decoder),
		sondespec_t("DFM06/09", 1.5e4, &dfm09decoder),
		sondespec_t("iMS100/RS-11G", 2e4, &ims100decoder),
		sondespec_t("M10/M20", 5e4, &m10decoder),
		sondespec_t("iMet-4", 2e4, &imet4decoder),
		sondespec_t("SRS-C50", 2e4, &c50decoder),
		sondespec_t("MRZ-N1", 2e4, &mrzn1decoder),
	};
	int selectedType = -1;
	radiosonde::DecoderBlock *activeDecoder;

	using Snapshot = std::shared_ptr<const SondeFullData>;
	LatestValue<Snapshot> pendingTelemetry;
	Snapshot displayedTelemetry;
	std::shared_ptr<SondeLog> log = std::make_shared<SondeLog>();
	uint64_t track = 1; // Advanced on the owner after the active decoder has stopped.
	// Runs while a log file is being opened or closed, also without a frame.
	static constexpr std::chrono::milliseconds OutputPollInterval{50};
	gui::UiTimer outputTimer{[this] { pollOutputs(); }};

	static void menuHandler(void *ctx);
	static void sondeDataHandler(SondeFullData *data, void *ctx);
	static void onTypeSelected(void *ctx, int selection);
	void changeOutput(SondeLog::File file, LogOutput& output, bool previouslyEnabled);
	void pollOutputs();
	void pollOutput(SondeLog::File file, LogOutput& output, const char* configKey);
};
