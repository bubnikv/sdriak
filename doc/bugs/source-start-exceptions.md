# USRP and SoapySDR: a start that throws leaves the device open

**Date: 2026-12-30. Status: open; found by reading, not reproduced with hardware.**

UHD and SoapySDR report errors by throwing. Two places do not clean up after that.

## The source modules

`start()` in `source_modules/usrp_source/src/main.cpp` and
`source_modules/soapy_source/src/main.cpp` opens the device, configures it and
sets `running` at the end. When a call in between throws, `running` is still
false, so `stop()` returns at once. The device handle and stream stay as they
are: the device may remain open, and the next Play may fail.

`PlaybackSession::play()` shows the exception as the reason of a failed start
and calls the source's stop handler, which is not enough here.

Fix: release what was opened when a step of `start()` throws, then let the
exception through. Needs a check with a USRP and a SoapySDR device: unplug it
after the source was selected, press Play, plug it in, press Play again.

## The headless server

`core/src/server.cpp` calls `sigpath::sourceManager.start()` and `tune()` for the
client's commands without the `PlaybackSession` and without catching. The
exception ends the server.
