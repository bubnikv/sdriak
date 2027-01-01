#pragma once
#include <atomic>
#include <chrono>
#include <vector>
#include <mutex>
#include <cmath>
#include <functional>
#include <dsp/buffer/buffer.h>
#include <gui/widgets/bandplan.h>
#include <gui/widgets/waterfall_history.h>
#include <signal_path/tuning_model.h>
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <utils/event.h>

#include <utils/opengl_include_code.h>

#define WATERFALL_RESOLUTION 1000000

namespace gui {
    class SpectrumLabels;
}

namespace ImGui {
    // How a waterfall shows one VFO of the tuning model.
    class WaterfallVFO {
    public:
        explicit WaterfallVFO(VfoTuning& tuning) : tuning(tuning) {}

        void setNotchOffset(double offset);
        void setNotchVisible(bool visible);
        void updateDrawingVars(double viewBandwidth, float dataWidth, double viewOffset, ImVec2 widgetPos, int fftHeight); // NOTE: Datawidth double???
        void draw(ImGuiWindow* window, bool selected);

        enum {
            REF_LOWER = VfoTuning::REF_LOWER,
            REF_CENTER = VfoTuning::REF_CENTER,
            REF_UPPER = VfoTuning::REF_UPPER,
            _REF_COUNT = VfoTuning::_REF_COUNT
        };

        VfoTuning& tuning; // must outlive this
        // Shorthands for reading tuning.state().
        const double& generalOffset = tuning.state().offset;
        const double& centerOffset = tuning.state().centerOffset;
        const double& lowerOffset = tuning.state().lowerOffset;
        const double& upperOffset = tuning.state().upperOffset;
        const double& bandwidth = tuning.state().bandwidth;
        const double& snapInterval = tuning.state().snapInterval;
        const int& reference = tuning.state().reference;
        const double& minBandwidth = tuning.state().minBandwidth;
        const double& maxBandwidth = tuning.state().maxBandwidth;
        const bool& bandwidthLocked = tuning.state().bandwidthLocked;
        const bool& outOfWindow = tuning.state().outOfWindow;

        double notchOffset = 0;
        bool notchVisible = false;

        bool leftClamped;
        bool rightClamped;

        ImVec2 rectMin;
        ImVec2 rectMax;
        ImVec2 lineMin;
        ImVec2 lineMax;
        ImVec2 wfRectMin;
        ImVec2 wfRectMax;
        ImVec2 wfLineMin;
        ImVec2 wfLineMax;
        ImVec2 lbwSelMin;
        ImVec2 lbwSelMax;
        ImVec2 rbwSelMin;
        ImVec2 rbwSelMax;
        ImVec2 wfLbwSelMin;
        ImVec2 wfLbwSelMax;
        ImVec2 wfRbwSelMin;
        ImVec2 wfRbwSelMax;
        ImVec2 notchMin;
        ImVec2 notchMax;

        bool redrawRequired = true; // for changes that are not in the tuning
        uint64_t drawnRevision = 0; // of the tuning
        bool lineVisible = true;

        ImU32 color = IM_COL32(255, 255, 255, 50);

        Event<double> onUserChangedNotch;
    };

    class WaterFall {
        TuningModel m_ownTuning; // before the members that refer to it
        TuningModel& m_tuning;
        gui::SpectrumLabels* const m_labels;

    public:
        // Shows and changes this tuning, which must outlive the widget. Without
        // one, the widget has its own. The same for the labels; without them, it
        // shows none.
        explicit WaterFall(TuningModel* tuning = nullptr, gui::SpectrumLabels* labels = nullptr);
        ~WaterFall();
        WaterFall(const WaterFall&) = delete;
        WaterFall& operator=(const WaterFall&) = delete;

        void init();

        void draw();
        float* getFFTBuffer();
        void pushFFT();
        int getRawFFTSize() const { return rawFFTSize; }

        void updatePallette(float colors[][3], int colorCount);
        void updatePalletteFromArray(const float* colors, int colorCount);

        void setCenterFrequency(double freq);
        double getCenterFrequency() const;

        void setBandwidth(double bandWidth);
        double getBandwidth();

        void setViewBandwidth(double bandWidth);
        double getViewBandwidth();

        void setViewOffset(double offset);
        double getViewOffset();

        void setFFTMin(float min);
        float getFFTMin();

        void setFFTMax(float max);
        float getFFTMax();

        void setWaterfallMin(float min);
        float getWaterfallMin();

        void setWaterfallMax(float max);
        float getWaterfallMax();

        void setZoom(double zoomLevel);
        void setOffset(double zoomOffset);

        bool getAutorangeRef(float& refDb, int lines = 1);
        void freeAutorangeScratch();

        void selectFirstVFO();

        void showWaterfall();
        void hideWaterfall();

        void showBandplan();
        void hideBandplan();

        void setFFTHeight(int height);
        int getFFTHeight();

        void setRawFFTSize(int size);
        // Discard the lines from the previous frequency span.
        void resetHistory();

        // Zoom wheel and pinch go here first; returning true consumes them
        // and the local view zoom stays unchanged (server zoom).
        std::function<bool(float steps)> zoomOverride;

        void setFullWaterfallUpdate(bool fullUpdate);

        void setBandPlanPos(int pos);

        void setFFTHold(bool hold);
        void setFFTHoldSpeed(float speed);

        void setFFTSmoothing(bool enabled);
        void setFFTSmoothingSpeed(float speed);

        float* acquireLatestFFT(int& width);
        void releaseLatestFFT();
        // Copy a newly rendered trace for off-thread analysis. A busy
        // producer, stale trace, or undersized buffer returns zero.
        int tryCopyLatestFFT(float* bins, int capacity, std::chrono::steady_clock::time_point after,
                             std::chrono::steady_clock::time_point& capturedAt);

        bool centerFreqMoved = false;
        bool vfoFreqChanged = false;
        bool bandplanEnabled = false;
        bandplan::BandPlan_t* bandplan = NULL;

        bool mouseInFFTResize = false;
        bool mouseInFreq = false;
        bool mouseInFFT = false;
        bool mouseInWaterfall = false;

        // The selected VFO in the latest spectrum; blank without usable data.
        struct SignalInfo {
            float level = -INFINITY;    // peak in the passband (dBFS)
            float levelMax = -INFINITY; // its peak hold over the last few FFT frames
            float snr = NAN;            // dB
        };
        // All of one spectrum. Any thread.
        SignalInfo selectedVFOSignal() const {
            std::lock_guard lock(m_signalMtx);
            return m_signal;
        }

        // Shows a VFO of the tuning model until removeVFO().
        void addVFO(const std::string& name, VfoTuning& tuning);
        void removeVFO(const std::string& name);
        // Changed on the UI thread under buf_mtx, for pushFFT() on another thread.
        std::map<std::string, WaterfallVFO*> vfos;
        // Select with TuningModel::selectVfo().
        const std::string& selectedVFO;
        // The selected VFO, or nullptr when none is selected or the name no
        // longer has a VFO. Never use vfos[selectedVFO]: operator[] would
        // insert a null entry for a stale name.
        WaterfallVFO* getSelectedVFO() const {
            const auto it = vfos.find(selectedVFO);
            return (it == vfos.end()) ? nullptr : it->second;
        }

        struct FFTRedrawArgs {
            ImVec2 min;
            ImVec2 max;
            double lowFreq;
            double highFreq;
            double freqToPixelRatio;
            double pixelToFreqRatio;
            ImGuiWindow* window;
        };

        Event<FFTRedrawArgs> onFFTRedraw;

        struct InputHandlerArgs {
            ImVec2 fftRectMin;
            ImVec2 fftRectMax;
            ImVec2 freqScaleRectMin;
            ImVec2 freqScaleRectMax;
            ImVec2 waterfallRectMin;
            ImVec2 waterfallRectMax;
            double lowFreq;
            double highFreq;
            double freqToPixelRatio;
            double pixelToFreqRatio;
        };

        bool inputHandled = false;
        bool VFOMoveSingleClick = false;
        Event<InputHandlerArgs> onInputProcess;

        enum {
            REF_LOWER,
            REF_CENTER,
            REF_UPPER,
            _REF_COUNT
        };

        enum {
            BANDPLAN_POS_BOTTOM,
            BANDPLAN_POS_TOP,
            _BANDPLAN_POS_COUNT
        };

        ImVec2 fftAreaMin;
        ImVec2 fftAreaMax;
        ImVec2 freqAreaMin;
        ImVec2 freqAreaMax;
        ImVec2 wfMin;
        ImVec2 wfMax;

    private:
        void drawContents();
        void placeLabels();
        void drawLabels();
        void drawWaterfall();
        void drawFFT();
        void drawVFOs();
        void drawBandPlan();
        float bandPlanHeight() const;
        void processInputs(bool fftResizePillVisible, const ImVec2& fftResizePillCenter);
        // Pan the view by viewDelta Hz: positive moves the view up in frequency, sliding the
        // spectrum left on screen. Callers negate as their input device requires.
        void panView(double viewDelta, bool respectCenterFrequencyLock = false);
        void onPositionChange();
        void onResize();
        void updateWaterfallFb(bool discardTexture = false);
        void projectWaterfallHistory();
        void colorWaterfallRow(int slot, const float* spectrum);
        void updateWaterfallTexture();
        void updateAllVFOs(bool checkRedrawRequired = false);
        bool calculateVFOSignalInfo(const float* fftLine, WaterfallVFO* vfo, float& strength, float& snr);
        bool collectAutorangeBins(std::vector<float>& out, int lines); // pooled visible raw bins minus edges/DC notch

        std::atomic<bool> waterfallUpdate{false};

        uint32_t waterfallPallet[WATERFALL_RESOLUTION];

        ImVec2 widgetPos;
        ImVec2 widgetEndPos;
        ImVec2 widgetSize;

        ImVec2 lastWidgetPos;
        ImVec2 lastWidgetSize;
        uint64_t lastScaleEpoch = 0;

        ImGuiWindow* window;

        GLuint textureId;

        std::recursive_mutex buf_mtx;
        std::recursive_mutex latestFFTMtx;
        std::mutex smoothingBufMtx;

        float vRange;

        int maxVSteps;
        int maxHSteps;

        int dataWidth;           // Width of the FFT and waterfall
        int fftHeight;           // Height of the fft graph
        int waterfallHeight = 0; // Height of the waterfall

        double viewBandwidth;
        double viewOffset;

        // Frequencies at the edges of the view.
        double lowerFreq() const { return (getCenterFrequency() + viewOffset) - (viewBandwidth / 2.0); }
        double upperFreq() const { return (getCenterFrequency() + viewOffset) + (viewBandwidth / 2.0); }
        double range;

        float lastDrag;

        int vfoRef = REF_CENTER;

        // Ranges
        float fftMin;
        float fftMax;
        float waterfallMin;
        float waterfallMax;

        std::atomic<int> rawFFTSize{0};
        WaterfallHistory history;
        dsp::buffer::Buffer<float> latestFFT;
        dsp::buffer::Buffer<float> latestFFTHold;
        dsp::buffer::Buffer<float> smoothingBuf;
        std::vector<float> autorangeVals;    // pooled surviving-bin buffer for the range estimators
        std::unique_ptr<uint32_t[]> waterfallFb;
        std::vector<float> projectionScratch;
        std::vector<uint8_t> textureFreshRows;
        struct TextureRow {
            double left = 0.0;
            double width = 0.0;
        };
        std::vector<TextureRow> projectedTextureRows;
        std::vector<TextureRow> textureRows;
        int projectedRows = 0;
        bool reprojectAgain = false;
        int textureWidth = 0;
        int textureHeight = 0;

        bool draggingFW = false;
        int FFTAreaHeight;
        int newFFTAreaHeight;

        bool waterfallVisible = true;
        bool bandplanVisible = false;

        bool _fullUpdate = true;

        int bandPlanPos = BANDPLAN_POS_BOTTOM;

        bool fftHold = false;
        float fftHoldSpeed = 0.3f;

        bool fftSmoothing = false;
        float fftSmoothingAlpha = 0.5;
        float fftSmoothingBeta = 0.5;

        // Shared rolling window over the last few FFT frames for the selected
        // VFO: the peak readout holds the max in-band level, the noise floor is
        // the out-of-VFO-subband average over the same window, and the SNR is
        // the held peak over that averaged noise. Buffers share
        // levelHistoryPos/Count and reset together.
        static constexpr int LEVEL_HOLD_FRAMES = 10;
        float levelHistory[LEVEL_HOLD_FRAMES];
        float noiseHistory[LEVEL_HOLD_FRAMES];
        int levelHistoryPos = 0;
        int levelHistoryCount = 0;
        std::string levelHistoryVFO = ""; // VFO the level history belongs to
        mutable std::mutex m_signalMtx; // only for copying m_signal
        SignalInfo m_signal;

        // UI Select elements
        bool fftResizeSelect = false;
        bool fftResizePending = false;    // Android: touch near the divider, drag direction not decided yet
        ImVec2 fftResizePendingPos;
        float fftResizeGrabOffset = 0.0f; // grab-point offset so the divider doesn't jump to the finger/cursor
        bool freqScaleSelect = false;
        bool vfoSelect = false;           // first press selected a different VFO; suppress input until release
        bool vfoBorderSelect = false;
        WaterfallVFO* relatedVfo = NULL;
        ImVec2 mouseDownPos;

        ImVec2 lastMousePos;
        std::chrono::steady_clock::time_point latestFFTTime{};
    };
};
