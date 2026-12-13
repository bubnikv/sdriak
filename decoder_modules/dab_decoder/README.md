# DAB/DAB+ decoder

SDRIAK builds the module by default. Fresh installs and upgrades get an
enabled **DAB Decoder** in Module Manager. Upgrades keep any existing DAB
instance and its settings. Tune the decoder's VFO to a Band III DAB ensemble,
choose an audio service in its panel, and select the output device in Sinks.
The 1.712 MHz VFO matches the DAB channel raster and feeds the receiver
2.048 MS/s IQ. Replay an IQ recording centred on the ensemble with File
Source to use the same path offline.

The receiver supports Mode I, classic DAB MP2 and DAB+ HE-AAC stereo or mono
audio, dynamic labels and MOT slideshow images. Tuning the VFO or the source
restarts the receiver on the new ensemble. The decoder remembers the service
chosen on each ensemble, by ensemble and service ID, in
`dab_decoder_config.json`, and plays the first service of an ensemble it has
not seen.

When the current FIG 0/7 configuration counter changes, the receiver reads
the ensemble again. This also handles reception gaps that hide the
announcement. For ensembles that provide only FIG 0/0, the receiver follows
the change flags. The service that was playing resumes by service ID, even
if it moved to another subchannel. The decoder waits up to six seconds for
it to reappear before it plays another service.

The panel shows the synchronisation state, frequency offset and signal level,
the bit rate and protection of the service, and the error state of the audio
chain: superframe firecode, Reed-Solomon and AAC access units for DAB+, and the
audio decoder for both.

## Threads and instruction sets

The OFDM demodulator runs on DAB-Radio's own threads. It hands each 96 ms
frame to a service decoding thread through a queue of four frames, so the FIC
and audio decoding run alongside the demodulation of the next frame.

DAB-Radio chooses its Viterbi decoder kernel from the compiler's target flags.
On x86 the module compiles that decoder three times, for plain x86, SSE4.1 and
AVX2, each copy in its own namespace, and picks one with CPUID when the first
receiver starts. AArch64 always uses NEON. The rest of DAB-Radio uses the
baseline instruction set; FFTW chooses its own kernels at run time.

## Third-party code

The module fetches DAB-Radio and ViterbiDecoderCpp at the revisions and SHA-256
digests in `dependencies.cmake`. FAAD2, mpg123 and fmt come from the usual
`deps/` install prefix. Configure with `-DOPT_BUILD_DEPS=ON` to build that
prefix automatically, or point `CMAKE_PREFIX_PATH` at a matching prebuilt
prefix. Corresponding source for a redistributed build includes these
revisions, this module, its `patches/` directory, and the build files that apply
the patches.
Their license texts ship in every package in
`root/res/licenses/THIRD_PARTY_NOTICES.txt`.

| Component | License |
|---|---|
| [DAB-Radio](https://github.com/williamyang98/DAB-Radio/tree/0a09ba34a40286cf77e0c48aa47cac64b86341ef) by William Yang | MIT, with separate notices for the included code by Phil Karn (LGPL) and Tristan Brindle (BSL-1.0) |
| [ViterbiDecoderCpp](https://github.com/williamyang98/ViterbiDecoderCpp/tree/5749af98be5654771154d58aa7c1283bba792fb4) by William Yang | LGPL-2.1 |
| [fmt](https://github.com/fmtlib/fmt/tree/0147e08225db261f5689fc17a986ede7f1db56f0) by Victor Zverovich and contributors | MIT |
| [FAAD2](https://github.com/knik0/faad2/tree/693690e37f417d394a5e65296c75c2d971ffec58) by M. Bakker and contributors | GPL-2.0-or-later |
| [mpg123](https://github.com/madebr/mpg123/tree/31d1d478177ce923260cb6c69f037b9932c4dae5) by Michael Hipp and contributors | LGPL-2.1 |

Code from FAAD2 is copyright (c) Nero AG, www.nero.com.

William Yang wrote DAB-Radio, ViterbiDecoderCpp, and the standalone
[SDR++ DAB Radio plugin](https://github.com/williamyang98/SDRPlusPlus-DAB-Radio-Plugin),
whose first commit dates to December 2022. The standalone plugin, SDR++ Brown,
and SDRIAK all use DAB-Radio revision `0a09ba34`. The decoupled service
decoding thread, the signal and audio error indicators and the slideshow follow
the standalone plugin's design.

Alexandre Rouma (Ryzerth) introduced the experimental SDR++ `dab_decoder` in
`79dd5bdc`. Sanny Sanoff (sannysanoff) committed the SDR++ Brown radio-mode
integration in `cb6c6a8e` and `f4bb0ad4`. Brown's module metadata names
Alexander Bitney as its author. Brown credits Youssef Touil (prog) for the
SDR# reference engine changes carried in Brown's VDK patch.

SDRIAK integrates Yang's upstream differential demodulator through its own
VFO, service selector, and audio pipeline. It follows Brown's dependency
pins and guards the same coarse-frequency interpolation against silence.
The changes to DAB-Radio are git patches in `patches/`, applied to a copy of
its source tree at configure time: FFTW planner locking, the profiler, the
silence guard and atomic frequency offsets; the FIG 0/0 and C/N handling that
reconfiguration needs; the hooks for the run-time choice of the Viterbi
kernel; and an SSE4.1 gate on the PLL kernel for x86 targets without it.
