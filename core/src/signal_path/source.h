#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <map>
#include <dsp/stream.h>
#include <dsp/types.h>
#include <signal_path/source_controls.h>
#include <utils/event.h>

class SourceManager {
public:
    SourceManager();

    // What the module opens to get IQ. One answer per module; the menus
    // derive their grouping from it (gui/menus/source_groups.h).
    enum class SourceInterface {
        LocalDevice,         // hardware attached to this machine: USB/PCIe via a vendor
                             // library or libusb, or an OS audio device
        LocalNetworkDevice,  // device protocol to hardware on the local network segment
        DriverLayer,         // multi-backend driver framework, i.e. SoapySDR: its plugins
                             // reach USB hardware (SoapyRTLSDR, SoapyAirspy, ...) as well
                             // as network servers (SoapyRemote, SoapyRTLTCP, SoapySpyServer,
                             // ...), so the transport is known only per selected device
        NetworkClient,       // connects to a server program by host:port
        File,                // recording on disk
    };

    // Facts the source declares about itself, fixed at registration.
    struct SourceInfo {
        // Not `interface`: Windows' combaseapi.h defines that as a macro.
        SourceInterface sourceInterface = SourceInterface::LocalDevice;
    };

    struct SourceHandler {
        dsp::stream<dsp::complex_t>* stream;
        void (*menuHandler)(void* ctx);
        void (*selectHandler)(void* ctx);
        void (*deselectHandler)(void* ctx);
        void (*startHandler)(void* ctx);
        void (*stopHandler)(void* ctx);
        void (*tuneHandler)(double freq, void* ctx);
        void* ctx;
        // Once per GUI frame while the source is selected, on the UI thread,
        // after the VFOs took the waterfall's changes (MainWindow::draw()).
        // The place to read VFO geometry or apply state a network thread
        // reported. Never called in --server mode.
        void (*uiTickHandler)(void* ctx) = nullptr;
        // Headless server control lock held. An empty result means applied.
        const char* (*applyStartupControl)(const std::string& id, const source_controls::Value& value, void* ctx) = nullptr;
        // Headless server control lock held. An empty result means the action started.
        std::string (*runStartupAction)(const std::string& id, void* ctx) = nullptr;
        SourceInfo info;
    };

    enum TuningMode {
        NORMAL,
        PANADAPTER
    };

    void registerSource(std::string name, SourceHandler* handler);
    struct ServerUpdate {
        std::string playbackError;
        // Sends capable clients a menu invalidation, and each one costs a
        // full menu round trip. The tick runs every 100 ms, so report only
        // discrete state changes, never values that change while streaming
        // such as rates, counters or buffer levels.
        bool menuChanged = false;
    };

    // Optional callback under the headless server's control lock.
    void registerSource(std::string name, SourceHandler* handler, ServerUpdate (*serverTick)(void*));
    void unregisterSource(std::string name);
    void selectSource(std::string name);
    void showSelectedMenu();
    const char* applyStartupControl(const std::string& id, const source_controls::Value& value);
    std::string runStartupAction(const std::string& id);
    // GUI callers must run on the UI thread. Headless callers must hold the server control lock.
    void start();
    void stop();
    void tune(double freq);
    // Called by the selected source's owner for an observed receiver center.
    // False means pending GUI input needs to be processed before applying it.
    bool reportCenterFrequency(double hardwareFrequency);
    // The display's part in a reported frequency. Without one, as in --server
    // mode, a report is taken at once.
    struct Display {
        // The user has moved the tuning and that has not been handled yet.
        bool (*inputPending)() = nullptr;
        // Show this centre, in the display domain; the source is there already.
        void (*showCenter)(double frequency) = nullptr;
    };
    void setDisplay(const Display& connected) { display = connected; }
    void setTuningOffset(double offset);
    // Converter offset: hardware frequency = display frequency + offset.
    double getTuningOffset() const { return tuneOffset; }
    double getRadioFrequency() const { return currentFreq.load() + tuneOffset; }
    void setTuningMode(TuningMode mode);
    // Changes the local IF and installs an optional frequency sink. The
    // sink may be called by an off-thread tuning producer and must return promptly.
    void setPanadapter(double ifFrequency, std::function<void(double)> tuneRadio);
    // Replace the rig's frequency sink without retuning the SDR at its IF.
    void setPanadapterTuneHandler(std::function<void(double)> tuneRadio);
    // Apply the rig's reported frequency to the display without sending a tune.
    void reportPanadapterFrequency(double radioFrequency);
    // UI thread, once per app loop pass: from MainWindow::draw() after VFO
    // moves are reconciled, or at the end of a pass that drew no frame. The
    // selected source's uiTickHandler must not call ImGui or GL.
    void uiTick();
    ServerUpdate serverTick();
    void setPanadapterIF(double freq);

    // Constrain / release the main-window frequency selector. Sources pass
    // their NATIVE hardware tuning range (min/max at the antenna port); the
    // manager shifts it into the display domain by the current tuning offset,
    // so an up/down-converter offset keeps the limit correct. Kept in sync
    // whenever the offset changes.
    void setTuningLimits(double minFreq, double maxFreq);
    void clearTuningLimits();

    std::vector<std::string> getSourceNames();
    // nullptr when no source of that name is registered.
    const SourceInfo* getSourceInfo(const std::string& name) const;

    Event<std::string> onSourceRegistered;
    Event<std::string> onSourceUnregister;
    Event<std::string> onSourceUnregistered;
    Event<double> onRetune;

private:
    std::map<std::string, SourceHandler*> sources;
    std::string selectedName;
    SourceHandler* selectedHandler = NULL;
    double tuneOffset = 0.0;
    std::atomic<double> currentFreq{0.0};
    double ifFreq = 0.0;
    Display display;
    struct Panadapter {
        double ifFrequency;
        std::function<void(double)> tuneRadio;
    };
    std::shared_ptr<const Panadapter> panadapter;
    void applyTuning(double frequency, bool tuneRadio);
    bool reportTuningFrequency(double hardwareFrequency);
    dsp::stream<dsp::complex_t> nullSource;

    // Native (hardware-domain) frequency limit last requested by the source,
    // plus whether one is active. applyTuningLimits() converts it into the
    // display-domain limits of the tuning model.
    bool tuningLimitEnabled = false;
    double tuningLimitMin = 0.0;
    double tuningLimitMax = 0.0;
    void applyTuningLimits();
    std::map<SourceHandler*, ServerUpdate (*)(void*)> serverTicks;
};
