# Agents: SDRIAK

SDRIAK is a cross-platform SDR receiver (Windows, Linux, macOS, Android), a
fork of SDR++. Start here.

* **Build:** all third-party libraries are built from source by the CMake
  project in [deps/](deps/CMakeLists.txt). Windows: [doc/build-windows.md](doc/build-windows.md);
  Linux AppImage: [doc/appimage.md](doc/appimage.md); every platform: the
  [CI workflows](.github/workflows).
* **Before you say a change is done:** run `python scripts/check.py`
  (architecture rules, build, tests) and report its result. It must pass. Never
  raise a count in `scripts/architecture_baseline.json` to get there without
  asking; lower it with `scripts/check_architecture.py --update`. A bug fix
  comes with a test that fails without it.
* **Open live checks:** a change that only a device, a live server or the running
  application can prove gets an entry in
  [doc/todo/open-checks.md](doc/todo/open-checks.md) in the same commit. Never
  call it verified until someone has seen it work.
* **Code and documentation conventions:** [contributing.md](contributing.md).
* **Documentation layout and index:** [doc/README.md](doc/README.md) — design
  in `doc/design/`, outside research in `doc/research/`, planned work in
  `doc/todo/`, known defects in `doc/bugs/`.
* **Module notes:** some modules carry their own `AGENTS.md`
  (for example [source_modules/kiwisdr_source/AGENTS.md](source_modules/kiwisdr_source/AGENTS.md)).
* **Related public projects:** listed at the end of [doc/README.md](doc/README.md).
* **Private notes:** if a `private/` folder is checked out next to this file,
  read `private/AGENTS.md` first. Never link to it or quote it from files in
  this repository.
* **Public servers:** network sources talk to receivers run by volunteers.
  Probe one receiver at a time, with pauses; never sweep them in parallel.
