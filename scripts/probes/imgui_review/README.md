# ImGui 1.91.9b review probes

Hand-written probes and smoke tests from the ImGui 1.87 → 1.91.9b update review (13–14 December 2026, the update is
commit `24ebbe5b`). Kept from the review workspace `build-msvc-x64-relwithdebinfo/imgui-review-24ebbe5b/` when it was
deleted; its source snapshot and build output were dropped.

* `probe.cpp`, `wire-probe.cpp`, `protocol-version-probe.cpp`, `deactivate-probe.cpp`, `physical-control-probe.cpp`:
  small programs against `gui/smgui.h` (what the SmGui remote-menu protocol transmits and receives).
* `typed-connect-smoke.ps1`, `typed-connect-reply-smoke.ps1`, `typed-startup-smoke.ps1`: smoke tests of the SpyServer
  and RFspace source modules through typed connect and startup.
* `run-*.cmd`, `verify-probe.cmd`: how they were built and run. They name paths inside the deleted workspace (its
  `source/` snapshot and build folders), so adjust them before reuse.

Not built by CMake; nothing here contacts a server unless a smoke test is pointed at one.
