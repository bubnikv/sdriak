# DAB/DAB+ decoder

SDRIAK builds the module by default. Enable **DAB Decoder** in Module Manager,
tune its VFO to a Band III DAB ensemble, and choose an audio service in the
decoder panel. Select the output device in Sinks. The VFO feeds the receiver
2.048 MS/s IQ. Replay an IQ recording centred on the ensemble with File
Source to use the same path offline.

The receiver supports Mode I, classic DAB MP2 and DAB+ HE-AAC stereo or mono
audio, and dynamic labels. The first available audio service plays
automatically. Tune between ensembles with the decoder VFO.

## Third-party code

The module fetches DAB-Radio and ViterbiDecoderCpp at the revisions and SHA-256
digests in `dependencies.cmake`. FAAD2, mpg123 and fmt come from the usual
`deps/` install prefix. Configure with `-DOPT_BUILD_DEPS=ON` to build that
prefix automatically, or point `CMAKE_PREFIX_PATH` at a matching prebuilt
prefix. Corresponding source for a redistributed build includes these
revisions, this module, and the build files that apply the integration changes.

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
and SDRIAK all use DAB-Radio revision `0a09ba34`.

Alexandre Rouma (Ryzerth) introduced the experimental SDR++ `dab_decoder` in
`79dd5bdc`. Sanny Sanoff (sannysanoff) committed the SDR++ Brown radio-mode
integration in `cb6c6a8e` and `f4bb0ad4`. Brown's module metadata names
Alexander Bitney as its author. Brown credits Youssef Touil (prog) for the
SDR# reference engine changes carried in Brown's VDK patch.

SDRIAK integrates Yang's upstream differential demodulator through its own
VFO, service selector, and audio pipeline. It follows Brown's dependency
pins and guards the same coarse-frequency interpolation against silence,
with local changes for FFTW planner locking and profiling.
