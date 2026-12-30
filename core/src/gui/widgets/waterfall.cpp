#include <gui/widgets/waterfall.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imutils.h>
#include <algorithm>
#include <cmath>
#include <utility>
#include <volk/volk.h>
#include <dsp/buffer/buffer.h>   // volk-aligned alloc for the FFT buffers volk touches
#include <utils/flog.h>
#include <utils/freq_formatting.h>
#include <gui/gui.h>
#include <gui/spectrum_labels.h>
#include <array>
#include <gui/style.h>
#include <gui/tuner.h>
#ifdef __ANDROID__
#include <android_backend.h>
#endif

// OpenGL 1.2. The Windows SDK header stops at 1.1.
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

float DEFAULT_COLOR_MAP[][3] = {
    { 0x00, 0x00, 0x20 },
    { 0x00, 0x00, 0x30 },
    { 0x00, 0x00, 0x50 },
    { 0x00, 0x00, 0x91 },
    { 0x1E, 0x90, 0xFF },
    { 0xFF, 0xFF, 0xFF },
    { 0xFF, 0xFF, 0x00 },
    { 0xFE, 0x6D, 0x16 },
    { 0xFF, 0x00, 0x00 },
    { 0xC6, 0x00, 0x00 },
    { 0x9F, 0x00, 0x00 },
    { 0x75, 0x00, 0x00 },
    { 0x4A, 0x00, 0x00 }
};

// TODO: Fix this hacky BS

double freq_ranges[] = {
    1.0, 2.0, 2.5, 5.0,
    10.0, 20.0, 25.0, 50.0,
    100.0, 200.0, 250.0, 500.0,
    1000.0, 2000.0, 2500.0, 5000.0,
    10000.0, 20000.0, 25000.0, 50000.0,
    100000.0, 200000.0, 250000.0, 500000.0,
    1000000.0, 2000000.0, 2500000.0, 5000000.0,
    10000000.0, 20000000.0, 25000000.0, 50000000.0
};

inline double findBestRange(double bandwidth, int maxSteps) {
    for (int i = 0; i < 32; i++) {
        if (bandwidth / freq_ranges[i] < (double)maxSteps) {
            return freq_ranges[i];
        }
    }
    return 50000000.0;
}

inline void doZoom(int offset, int width, int inSize, int outSize, const float* in, float* out) {
    // NOTE: REMOVE THAT SHIT, IT'S JUST A HACKY FIX
    if (offset < 0) {
        offset = 0;
    }
    if (width > 524288) {
        width = 524288;
    }

    float factor = (float)width / (float)outSize;
    float sFactor = ceilf(factor);
    float uFactor;
    float id = offset;
    float maxVal;
    int sId;
    for (int i = 0; i < outSize; i++) {
        maxVal = -INFINITY;
        sId = (int)id;
        uFactor = (sId + sFactor > inSize) ? sFactor - ((sId + sFactor) - inSize) : sFactor;
        for (int j = 0; j < uFactor; j++) {
            if (in[sId + j] > maxVal) { maxVal = in[sId + j]; }
        }
        out[i] = maxVal;
        id += factor;
    }
}

namespace ImGui {
    WaterFall::WaterFall(TuningModel* tuning, gui::SpectrumLabels* labels)
        : m_tuning(tuning ? *tuning : m_ownTuning), m_labels(labels), selectedVFO(m_tuning.selectedVfo()) {
        fftMin = -70.0;
        fftMax = 0.0;
        waterfallMin = -70.0;
        waterfallMax = 0.0;
        FFTAreaHeight = 300;
        newFFTAreaHeight = FFTAreaHeight;
        fftHeight = FFTAreaHeight - 50;
        dataWidth = 600;
        projectionScratch.resize(dataWidth);
        lastWidgetPos.x = 0;
        lastWidgetPos.y = 0;
        lastWidgetSize.x = 0;
        lastWidgetSize.y = 0;
        latestFFT = dsp::buffer::alloc<float>(dataWidth);
        latestFFTHold = dsp::buffer::alloc<float>(dataWidth);
        // Fill with the "hide everything" sentinel so the buffers hold a
        // well-defined value before the first FFT frame / onResize() fill.
        for (int i = 0; i < dataWidth; i++) {
            latestFFT[i] = -1000.0f;
            latestFFTHold[i] = -1000.0f;
        }
        viewBandwidth = 1.0;

        updatePallette(DEFAULT_COLOR_MAP, 13);
    }

    void WaterFall::init() {
        glGenTextures(1, &textureId);
    }

    // Diagonal hatch over a VFO passband outside the IQ window.
    static void drawOutOfWindowHatch(ImDrawList* drawList, ImVec2 min, ImVec2 max) {
        if (max.x <= min.x || max.y <= min.y) { return; }
        const float step = style::dp(6.0f);
        const ImU32 col = IM_COL32(255, 80, 80, 150);
        drawList->PushClipRect(min, max, true);
        const float h = max.y - min.y;
        for (float x = min.x - h; x < max.x; x += step) {
            drawList->AddLine(ImVec2(x, max.y), ImVec2(x + h, min.y), col, style::lineWidth());
        }
        drawList->PopClipRect();
    }

    void WaterFall::drawFFT() {
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        // Calculate scaling factor
        float startLine = floorf(fftMax / vRange) * vRange;
        float vertRange = fftMax - fftMin;
        float scaleFactor = fftHeight / vertRange;
        char buf[100];

        ImU32 trace = ImGui::GetColorU32(ImGuiCol_PlotLines);
        ImU32 traceHold = ImGui::ColorConvertFloat4ToU32(gui::themeManager.fftHoldColor);
        ImU32 shadow = ImGui::GetColorU32(ImGuiCol_PlotLines, 0.2);
        ImU32 text = ImGui::GetColorU32(ImGuiCol_Text);
        float textVOffset = (float)style::scale(10.0f);

        // Vertical scale
        for (float line = startLine; line > fftMin; line -= vRange) {
            float yPos = fftAreaMax.y - ((line - fftMin) * scaleFactor);
            window->DrawList->AddLine(ImVec2(fftAreaMin.x, roundf(yPos)),
                                      ImVec2(fftAreaMax.x, roundf(yPos)),
                                      IM_COL32(50, 50, 50, 255), style::lineWidth());
            utils::formatTo(buf, "{}", (int)line);
            ImVec2 txtSz = ImGui::CalcTextSize(buf);
            window->DrawList->AddText(ImVec2(fftAreaMin.x - txtSz.x - textVOffset, roundf(yPos - (txtSz.y / 2.0))), text, buf);
        }

        // Horizontal scale
        double startFreq = ceilf(lowerFreq() / range) * range;
        double horizScale = (double)dataWidth / viewBandwidth;
        float scaleVOfsset = (float)style::scale(7.0f);
        for (double freq = startFreq; freq < upperFreq(); freq += range) {
            double xPos = fftAreaMin.x + ((freq - lowerFreq()) * horizScale);
            window->DrawList->AddLine(ImVec2(roundf(xPos), fftAreaMin.y + 1),
                                      ImVec2(roundf(xPos), fftAreaMax.y),
                                      IM_COL32(50, 50, 50, 255), style::lineWidth());
            window->DrawList->AddLine(ImVec2(roundf(xPos), fftAreaMax.y),
                                      ImVec2(roundf(xPos), fftAreaMax.y + scaleVOfsset),
                                      text, style::lineWidth());
            utils::formatScaledLabel(freq, buf);
            ImVec2 txtSz = ImGui::CalcTextSize(buf);
            window->DrawList->AddText(ImVec2(roundf(xPos - (txtSz.x / 2.0)), fftAreaMax.y + txtSz.y), text, buf);
        }

        // Data
        if (latestFFT != NULL && history.size() != 0) {
            for (int i = 1; i < dataWidth; i++) {
                double aPos = fftAreaMax.y - ((latestFFT[i - 1] - fftMin) * scaleFactor);
                double bPos = fftAreaMax.y - ((latestFFT[i] - fftMin) * scaleFactor);
                aPos = std::clamp<double>(aPos, fftAreaMin.y + 1, fftAreaMax.y);
                bPos = std::clamp<double>(bPos, fftAreaMin.y + 1, fftAreaMax.y);
                window->DrawList->AddLine(ImVec2(fftAreaMin.x + i - 1, roundf(aPos)),
                                          ImVec2(fftAreaMin.x + i, roundf(bPos)), trace, 1.0);
                window->DrawList->AddLine(ImVec2(fftAreaMin.x + i, roundf(bPos)),
                                          ImVec2(fftAreaMin.x + i, fftAreaMax.y), shadow, 1.0);
            }
        }

        // Hold
        if (fftHold && latestFFT != NULL && latestFFTHold != NULL && history.size() != 0) {
            for (int i = 1; i < dataWidth; i++) {
                double aPos = fftAreaMax.y - ((latestFFTHold[i - 1] - fftMin) * scaleFactor);
                double bPos = fftAreaMax.y - ((latestFFTHold[i] - fftMin) * scaleFactor);
                aPos = std::clamp<double>(aPos, fftAreaMin.y + 1, fftAreaMax.y);
                bPos = std::clamp<double>(bPos, fftAreaMin.y + 1, fftAreaMax.y);
                window->DrawList->AddLine(ImVec2(fftAreaMin.x + i - 1, roundf(aPos)),
                                          ImVec2(fftAreaMin.x + i, roundf(bPos)), traceHold, 1.0);
            }
        }

        FFTRedrawArgs args;
        args.min = fftAreaMin;
        args.max = fftAreaMax;
        args.lowFreq = lowerFreq();
        args.highFreq = upperFreq();
        args.freqToPixelRatio = horizScale;
        args.pixelToFreqRatio = viewBandwidth / (double)dataWidth;
        args.window = window;
        onFFTRedraw.emit(args);

        // X Axis
        window->DrawList->AddLine(ImVec2(fftAreaMin.x, fftAreaMax.y),
                                  ImVec2(fftAreaMax.x, fftAreaMax.y),
                                  text, style::lineWidth());
        // Y Axis
        window->DrawList->AddLine(ImVec2(fftAreaMin.x, fftAreaMin.y),
                                  ImVec2(fftAreaMin.x, fftAreaMax.y - 1),
                                  text, style::lineWidth());
    }

    void WaterFall::drawWaterfall() {
        if (waterfallHeight <= 0) { return; }
        projectWaterfallHistory();
        if (waterfallUpdate.exchange(false)) {
            updateWaterfallTexture();
        }
        window->DrawList->AddRectFilled(wfMin, wfMax, IM_COL32(0, 0, 0, 255));
        const auto [left, width] = _fullUpdate
            ? TextureRow{(viewOffset - viewBandwidth / 2.0) / m_tuning.span(), viewBandwidth / m_tuning.span()}
            : TextureRow{0.0, 1.0};
        // With full updates off, each uploaded row keeps its original
        // screen positions even when later rows use a different view.
        const auto displayRow = [this](int slot) {
            const auto row = textureRows[slot];
            return !_fullUpdate && row.width > 0.0 ? TextureRow{0.0, 1.0} : row;
        };
        for (int age = 0; age < history.size() && width > 0.0;) {
            const int slot = history.slot(age);
            const auto row = displayRow(slot);
            int count = 1;
            while (age + count < history.size() && slot + count < waterfallHeight) {
                const auto next = displayRow(slot + count);
                if (next.left != row.left || next.width != row.width) { break; }
                ++count;
            }
            if (row.width > 0.0) {
                const double start = std::max(left, row.left);
                const double end = std::min(left + width, row.left + row.width);
                if (start < end) {
                    const ImVec2 min(wfMin.x + dataWidth * ((start - left) / width), wfMin.y + age);
                    const ImVec2 max(wfMin.x + dataWidth * ((end - left) / width), min.y + count);
                    // Span the run's first to last texel centres. With a
                    // framebuffer scale above 1 a row covers several device
                    // pixels, and linear filtering would otherwise blend in
                    // the neighbouring slots, which may be other runs or rows
                    // still waiting for reprojection.
                    const ImVec2 uvMin((start - row.left) / row.width, (float(slot) + 0.5f) / textureHeight);
                    const ImVec2 uvMax((end - row.left) / row.width, (float(slot + count) - 0.5f) / textureHeight);
                    window->DrawList->AddImage((ImTextureID)(intptr_t)textureId, min, max, uvMin, uvMax);
                }
            }
            age += count;
        }
        
        ImVec2 mPos = ImGui::GetMousePos();

        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_None) &&
            IS_IN_AREA(mPos, wfMin, wfMax) && !gui::mainWindow.lockWaterfallControls && !inputHandled) {
            for (auto const& [name, vfo] : vfos) {
                window->DrawList->AddRectFilled(vfo->wfRectMin, vfo->wfRectMax, vfo->color);
                if (vfo->outOfWindow) { drawOutOfWindowHatch(window->DrawList, vfo->wfRectMin, vfo->wfRectMax); }
                if (!vfo->lineVisible) { continue; }
                window->DrawList->AddLine(vfo->wfLineMin, vfo->wfLineMax, (name == selectedVFO) ? IM_COL32(255, 0, 0, 255) : IM_COL32(255, 255, 0, 255), style::lineWidth());
            }
        }
    }

    void WaterFall::drawVFOs() {
        for (auto const& [name, vfo] : vfos) {
            vfo->draw(window, name == selectedVFO);
        }
    }

    // Pan view / spectrum when dragging the frequency scale or when mouse wheeling or left / right keys
    // and the mouse hovers over the frequency scale.
    // viewDelta moves the view, not the trace: positive shifts the view up in frequency, which slides
    // the spectrum left on screen. Each caller negates as its input device requires, so that the
    // device convention ("dragging right pulls the trace right") stays visible at the call site.
    //FIXME respectCenterFrequencyLock parameter is questionable.
    // Maybe it shall be dropped and the lock shall be respected always?
    void WaterFall::panView(double viewDelta, bool respectCenterFrequencyLock) {
        // Drag handling calls this every frame while the button is held. Do not
        // report a center-frequency change until the pointer actually moves.
        if (viewDelta == 0.0) { return; }

        if (tuner::vfoLockedToCenter()) {
            // The VFO is synchronized with the IQ center frequency and the VFO is locked to the center of the view
            // or as close as possible to the center of the view considering the zoom factor.
            // See normalTuningLocked()
            // Tune the radio while maintaining the view offset and view bandwidth.
            //FIXME respectCenterFrequencyLock is ignored on purpose.
            m_tuning.setCenterFrequency(getCenterFrequency() + viewDelta);
            centerFreqMoved = true;
        } else {
            viewOffset += viewDelta;
            if (viewOffset + (viewBandwidth / 2.0) > m_tuning.span() / 2.0) {
                double freqOffset = (viewOffset + (viewBandwidth / 2.0)) - (m_tuning.span() / 2.0);
                viewOffset = (m_tuning.span() / 2.0) - (viewBandwidth / 2.0);
                if (!respectCenterFrequencyLock || !m_tuning.centerLocked()) {
                    m_tuning.setCenterFrequency(getCenterFrequency() + freqOffset);
                    centerFreqMoved = true;
                }
            }
            if (viewOffset - (viewBandwidth / 2.0) < -(m_tuning.span() / 2.0)) {
                double freqOffset = (viewOffset - (viewBandwidth / 2.0)) + (m_tuning.span() / 2.0);
                viewOffset = (viewBandwidth / 2.0) - (m_tuning.span() / 2.0);
                if (!respectCenterFrequencyLock || !m_tuning.centerLocked()) {
                    m_tuning.setCenterFrequency(getCenterFrequency() + freqOffset);
                    centerFreqMoved = true;
                }
            }
        }


        // updateAllVFOs() and updateWaterfallFb() do nothing with tuner::vfoLockedToCenter(), but that may change in the future.
        if (! tuner::vfoLockedToCenter() && viewBandwidth != m_tuning.span()) {
            updateAllVFOs();
            if (_fullUpdate) { updateWaterfallFb(); };
        }
    }

    void WaterFall::addVFO(const std::string& name, VfoTuning& tuning) {
        removeVFO(name);
        vfos[name] = new WaterfallVFO(tuning);
    }

    void WaterFall::removeVFO(const std::string& name) {
        const auto it = vfos.find(name);
        if (it == vfos.end()) { return; }
        if (relatedVfo == it->second) {
            relatedVfo = NULL;
            vfoBorderSelect = false;
        }
        delete it->second;
        vfos.erase(it);
    }

    void WaterFall::selectFirstVFO() { m_tuning.selectFirstVfo(); }

    void WaterFall::processInputs(bool fftResizePillVisible, const ImVec2& fftResizePillCenter) {
        // Pre calculate useful values
        WaterfallVFO* selVfo = getSelectedVFO();
        ImVec2 mousePos = ImGui::GetMousePos();
        ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left);
        ImVec2 dragOrigin(mousePos.x - drag.x, mousePos.y - drag.y);

        bool mouseHovered, mouseHeld;
        bool mouseClicked = ImGui::ButtonBehavior(ImRect(fftAreaMin, wfMax), GetID("WaterfallID"), &mouseHovered, &mouseHeld,
                                                  ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_PressedOnClick);

        float splitterY = widgetPos.y + newFFTAreaHeight;
        bool mouseInFFTResizePill = false;
        mouseInFFTResize = false;
        if (waterfallVisible) {
            if (fftResizePillVisible) {
                // A 2 dp line cannot be hit reliably with a finger, so touch
                // style adds a visible pill that grabs immediately. This is a
                // visual/style choice independent of the platform-wide band
                // below: a touch-screen desktop needs the pill too.
                mouseInFFTResizePill = fabsf(dragOrigin.x - fftResizePillCenter.x) <= style::dp(24.0f) &&
                                       fabsf(dragOrigin.y - fftResizePillCenter.y) <= style::dp(18.0f);
            }

#ifdef __ANDROID__
            // Android always needs a finger-sized band, even if the optional
            // touch styling is disabled. Start it at the FFT area so it stays
            // clear of the menu splitter handle over the dB-scale strip.
            float separatorHitRadius = style::dp(12.0f);
            bool mouseInFFTResizeBand = dragOrigin.x > fftAreaMin.x && dragOrigin.x < fftAreaMax.x &&
                                        dragOrigin.y >= splitterY - separatorHitRadius && dragOrigin.y <= splitterY + separatorHitRadius;
#else
            // Desktop keeps a precise divider target. Touch style adds the pill
            // above instead of making this entire band steal nearby input.
            float separatorHitRadius = style::dp(2.0f);
            bool mouseInFFTResizeBand = dragOrigin.x > widgetPos.x && dragOrigin.x < widgetPos.x + widgetSize.x &&
                                        dragOrigin.y >= splitterY - separatorHitRadius && dragOrigin.y <= splitterY + separatorHitRadius;
#endif
            mouseInFFTResize = mouseInFFTResizePill || mouseInFFTResizeBand;
        }
        mouseInFreq = IS_IN_AREA(dragOrigin, freqAreaMin, freqAreaMax);
        mouseInFFT = IS_IN_AREA(dragOrigin, fftAreaMin, fftAreaMax);
        mouseInWaterfall = IS_IN_AREA(dragOrigin, wfMin, wfMax);

        float mouseWheel = ImGui::GetIO().MouseWheel;

        bool mouseMoved = false;
        if (mousePos.x != lastMousePos.x || mousePos.y != lastMousePos.y) { mouseMoved = true; }
        lastMousePos = mousePos;

        std::string hoveredVFOName;
        for (auto const& [name, _vfo] : vfos) {
            if (ImGui::IsMouseHoveringRect(_vfo->rectMin, _vfo->rectMax) || ImGui::IsMouseHoveringRect(_vfo->wfRectMin, _vfo->wfRectMax)) {
                hoveredVFOName = name;
                break;
            }
        }
        // An initial press on empty spectrum or on the already-selected VFO
        // may tune immediately. A different VFO is handled as selection below.
        bool allowVfoClickMove = hoveredVFOName.empty() || selectedVFO == hoveredVFOName;

        // draw() has already ended the drags of a released mouse.
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
#ifdef __ANDROID__
            if (fftResizePending) {
                // The touch was held back waiting for its drag direction and
                // turned out to be a plain tap — give it its original meaning:
                // select the VFO under the finger, or tune to the tap.
                fftResizePending = false;
                if (hoveredVFOName != "") {
                    m_tuning.selectVfo(hoveredVFOName);
                }
                else if (selVfo != NULL && (mouseInFFT || mouseInWaterfall)) {
                    int refCenter = mousePos.x - fftAreaMin.x;
                    if (refCenter >= 0 && refCenter < dataWidth) {
                        double off = ((((double)refCenter / ((double)dataWidth / 2.0)) - 1.0) * (viewBandwidth / 2.0)) + viewOffset;
                        off += getCenterFrequency();
                        off = (round(off / selVfo->snapInterval) * selVfo->snapInterval) - getCenterFrequency();
                        selVfo->tuning.setOffset(off);
                    }
                }
            }
#endif
        }

        bool targetFound = false;

        // If the mouse was clicked anywhere in the waterfall, check if the resize was clicked
        if (mouseInFFTResize) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
#ifdef __ANDROID__
                if (!mouseInFFTResizePill) {
                    // Not on the pill — hold the Android touch back until its
                    // drag direction is known (resolved below). This remains a
                    // platform behavior when touch styling, and therefore the
                    // optional immediate-grab pill, is disabled.
                    fftResizePending = true;
                    fftResizePendingPos = mousePos;
                }
                else {
                    fftResizeSelect = true;
                    fftResizeGrabOffset = splitterY - mousePos.y;
                    backend::hapticTick();
                }
#else
                fftResizeSelect = true;
                fftResizeGrabOffset = splitterY - mousePos.y;
#endif
                targetFound = true;
            }
        }

#ifdef __ANDROID__
        // A touch near the divider is on hold until its direction is known:
        // across the divider = resize, along it = the gesture the band would
        // otherwise steal (freq-scale pan or VFO tuning).
        if (fftResizePending) {
            float dx = mousePos.x - fftResizePendingPos.x;
            float dy = mousePos.y - fftResizePendingPos.y;
            if (std::max(fabsf(dx), fabsf(dy)) < style::dp(6.0f)) {
                return; // still undecided — swallow the touch for now
            }
            fftResizePending = false;
            if (fabsf(dy) > fabsf(dx)) {
                fftResizeSelect = true;
                fftResizeGrabOffset = splitterY - fftResizePendingPos.y;
                backend::hapticTick();
            }
            else if (mouseInFreq) {
                freqScaleSelect = true;
            }
            // else: the touch started in the waterfall part of the band; the
            // VFO-move branch below keys off the same drag origin and takes over.
        }
#endif

        // If mouse was clicked inside the central part, check what was clicked
        if (mouseClicked && !targetFound) {
            mouseDownPos = mousePos;

            // First, check if a VFO border was selected
            for (auto const& [name, _vfo] : vfos) {
                if (_vfo->bandwidthLocked) { continue; }
                if (_vfo->rectMax.x - _vfo->rectMin.x < 10) { continue; }
                bool resizing = false;
                if (_vfo->reference != REF_LOWER) {
                    if (IS_IN_AREA(mousePos, _vfo->lbwSelMin, _vfo->lbwSelMax)) { resizing = true; }
                    else if (IS_IN_AREA(mousePos, _vfo->wfLbwSelMin, _vfo->wfLbwSelMax)) {
                        resizing = true;
                    }
                }
                if (_vfo->reference != REF_UPPER) {
                    if (IS_IN_AREA(mousePos, _vfo->rbwSelMin, _vfo->rbwSelMax)) { resizing = true; }
                    else if (IS_IN_AREA(mousePos, _vfo->wfRbwSelMin, _vfo->wfRbwSelMax)) {
                        resizing = true;
                    }
                }
                if (!resizing) { continue; }
                relatedVfo = _vfo;
                vfoBorderSelect = true;
                targetFound = true;
                break;
            }

            // Next, check if a VFO was selected
            if (!targetFound && !hoveredVFOName.empty()) {
                if (selectedVFO != hoveredVFOName) {
                    m_tuning.selectVfo(hoveredVFOName);
                    // Selecting and moving are separate gestures. Latch this
                    // press until its release so motion from a finger (or a
                    // slightly moving mouse) cannot immediately drag the VFO.
                    vfoSelect = true;
                    // Clear hit state for the rest of this frame so the
                    // main-window wheel and arrow handlers stay inactive too.
                    mouseInFFTResize = false;
                    mouseInFreq = false;
                    mouseInFFT = false;
                    mouseInWaterfall = false;
                    targetFound = true;
                    return;
                }
            }

            // Now, check frequency scale
            if (!targetFound && mouseInFreq) {
                freqScaleSelect = true;
            }
        }

        // If the FFT resize bar was selected, resize FFT accordingly
        if (fftResizeSelect) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
            newFFTAreaHeight = mousePos.y + fftResizeGrabOffset - widgetPos.y;
            newFFTAreaHeight = style::clampSplit(newFFTAreaHeight, widgetSize.y, 150.0f, 50.0f);
            ImGui::GetForegroundDrawList()->AddLine(ImVec2(widgetPos.x, newFFTAreaHeight + widgetPos.y), ImVec2(widgetEndPos.x, newFFTAreaHeight + widgetPos.y),
                                                    ImGui::GetColorU32(ImGuiCol_SeparatorActive), style::lineWidth());
            return;
        }

        // If a vfo border is selected, resize VFO accordingly
        if (vfoBorderSelect) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            double dist = (relatedVfo->reference == REF_CENTER) ? fabsf(mousePos.x - relatedVfo->lineMin.x) : (mousePos.x - relatedVfo->lineMin.x);
            if (relatedVfo->reference == REF_UPPER) { dist = -dist; }
            double hzDist = dist * (viewBandwidth / (double)dataWidth);
            if (relatedVfo->reference == REF_CENTER) {
                hzDist *= 2.0;
            }
            hzDist = std::clamp<double>(hzDist, relatedVfo->minBandwidth, relatedVfo->maxBandwidth);
            relatedVfo->tuning.setBandwidth(hzDist);
            relatedVfo->tuning.onUserChangedBandwidth.emit(hzDist);
            return;
        }

        // If the frequency scale is selected, move it
        if (freqScaleSelect) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
            double deltax = drag.x - lastDrag;
            lastDrag = drag.x;
            // Negated: dragging right must pull the trace right with the pointer, i.e. move the view down.
            double viewDelta = -deltax * (viewBandwidth / (double)dataWidth);
            panView(viewDelta, true);
            return;
        }

        // Pinch-to-zoom from the Android gesture recognizer arrives on the
        // horizontal wheel axis (MouseWheelH) to avoid Ctrl key-state timing
        // issues.  Desktop Ctrl+scroll also zooms via the vertical axis.
        // Positive value = fingers apart / scroll up = zoom in (narrower view).
        float zoomWheel = 0.0f;
#ifdef __ANDROID__
        float mouseWheelH = ImGui::GetIO().MouseWheelH;
        if (mouseWheelH != 0.0f && (mouseInFFT || mouseInWaterfall || mouseInFreq))
            zoomWheel = mouseWheelH;
        else
#endif
        if (mouseWheel != 0.0f && ImGui::IsPhysicalCtrlDown() && (mouseInFFT || mouseInWaterfall || mouseInFreq))
            zoomWheel = mouseWheel;
        if (zoomWheel != 0.0f && zoomOverride && zoomOverride(zoomWheel)) { return; }
        if (zoomWheel != 0.0f) {
            double newBw = viewBandwidth * std::pow(0.9, (double)zoomWheel);
            newBw = std::clamp(newBw, m_tuning.span() / 200.0, m_tuning.span());
            // Anchor the zoom on the frequency under the cursor — the first
            // (tuning) finger when pinching on touch — so that frequency keeps
            // its screen position while the view stretches around it.
            double anchorX = (double)mousePos.x - fftAreaMin.x;
            if (newBw != viewBandwidth && anchorX >= 0.0 && anchorX < (double)dataWidth) {
                double norm = (anchorX / ((double)dataWidth / 2.0)) - 1.0;    // -1..1 across the view
                double anchorOff = viewOffset + (norm * viewBandwidth / 2.0); // Hz relative to center freq
                viewOffset = anchorOff - (norm * newBw / 2.0);                // setViewBandwidth clamps to band edges
            }
            setViewBandwidth(newBw);
            return;
        }

        // If the mouse wheel is moved on the frequency scale
        if (mouseWheel != 0.0f && mouseInFreq) {
            // Negated to match dragging: scrolling up slides the trace right, i.e. moves the view down.
            double viewDelta = -(double)mouseWheel * viewBandwidth / 20.0;
            panView(viewDelta);
            return;
        }

        // If the left and right keys are pressed while hovering the freq scale, move it too
        bool leftKeyPressed = ImGui::IsKeyPressed(ImGuiKey_LeftArrow);
        if ((leftKeyPressed || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) && mouseInFreq) {
            double viewDelta = leftKeyPressed ? (viewBandwidth / 20.0) : (-viewBandwidth / 20.0);
            panView(viewDelta);
            return;
        }

        // Finally, if nothing else was selected, just move the VFO
        if ((VFOMoveSingleClick ? ImGui::IsMouseClicked(ImGuiMouseButton_Left) : ImGui::IsMouseDown(ImGuiMouseButton_Left)) && (mouseInFFT | mouseInWaterfall) && (mouseMoved || allowVfoClickMove)) {
            if (selVfo != NULL) {
                int refCenter = mousePos.x - fftAreaMin.x;
                if (refCenter >= 0 && refCenter < dataWidth) {
                    double off = ((((double)refCenter / ((double)dataWidth / 2.0)) - 1.0) * (viewBandwidth / 2.0)) + viewOffset;
                    off += getCenterFrequency();
                    off = (round(off / selVfo->snapInterval) * selVfo->snapInterval) - getCenterFrequency();
                    selVfo->tuning.setOffset(off);
                }
            }
        }
        else if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            // Check if a VFO is hovered. If yes, show tooltip
            for (auto const& [name, _vfo] : vfos) {
                if (ImGui::IsMouseHoveringRect(_vfo->rectMin, _vfo->rectMax) || ImGui::IsMouseHoveringRect(_vfo->wfRectMin, _vfo->wfRectMax)) {
                    char buf[128];
                    ImGui::BeginTooltip();

                    ImGui::TextUnformatted(name.c_str());
                    if (_vfo->outOfWindow) { ImGui::TextUnformatted("Outside the server's IQ window"); }

                    if (ImGui::IsPhysicalCtrlDown()) {
                        ImGui::Separator();
                        utils::formatScaledLabel(_vfo->generalOffset + getCenterFrequency(), buf);
                        ImGui::Text("Frequency: %sHz", buf);
                        utils::formatScaledLabel(_vfo->bandwidth, buf);
                        ImGui::Text("Bandwidth: %sHz", buf);
                        ImGui::Text("Bandwidth Locked: %s", _vfo->bandwidthLocked ? "Yes" : "No");

                        float strength, snr;
                        bool infoValid = calculateVFOSignalInfo(history.latest(), _vfo, strength, snr);
                        if (infoValid) {
                            ImGui::Text("Strength: %0.1fdBFS", strength);
                            ImGui::Text("SNR: %0.1fdB", snr);
                        }
                        else {
                            ImGui::TextUnformatted("Strength: ---.-dBFS");
                            ImGui::TextUnformatted("SNR: ---.-dB");
                        }
                    }

                    ImGui::EndTooltip();
                    break;
                }
            }
        }

        // Handle Page Up to cycle through VFOs
        if (ImGui::IsKeyPressed(ImGuiKey_PageUp) && selVfo != NULL) {
            std::string next = (--vfos.end())->first;
            std::string lowest = "";
            double lowestOffset = INFINITY;
            double firstVfoOffset = selVfo->generalOffset;
            double smallestDistance = INFINITY;
            bool found = false;
            for (auto& [_name, _vfo] : vfos) {
                if (_vfo->generalOffset > firstVfoOffset && (_vfo->generalOffset - firstVfoOffset) < smallestDistance) {
                    next = _name;
                    smallestDistance = (_vfo->generalOffset - firstVfoOffset);
                    found = true;
                }
                if (_vfo->generalOffset < lowestOffset) {
                    lowestOffset = _vfo->generalOffset;
                    lowest = _name;
                }
            }
            m_tuning.selectVfo(found ? next : lowest);
        }

        // Handle Page Down to cycle through VFOs
        if (ImGui::IsKeyPressed(ImGuiKey_PageDown) && selVfo != NULL) {
            std::string next = (--vfos.end())->first;
            std::string highest = "";
            double highestOffset = -INFINITY;
            double firstVfoOffset = selVfo->generalOffset;
            double smallestDistance = INFINITY;
            bool found = false;
            for (auto& [_name, _vfo] : vfos) {
                if (_vfo->generalOffset < firstVfoOffset && (firstVfoOffset - _vfo->generalOffset) < smallestDistance) {
                    next = _name;
                    smallestDistance = (firstVfoOffset - _vfo->generalOffset);
                    found = true;
                }
                if (_vfo->generalOffset > highestOffset) {
                    highestOffset = _vfo->generalOffset;
                    highest = _name;
                }
            }
            m_tuning.selectVfo(found ? next : highest);
        }
    }

    bool WaterFall::calculateVFOSignalInfo(const float* fftLine, WaterfallVFO* _vfo, float& strength, float& snr) {
        if (fftLine == NULL) { return false; }

        // Calculate FFT index data
        double vfoMinSizeFreq = _vfo->centerOffset - _vfo->bandwidth;
        double vfoMinFreq = _vfo->centerOffset - (_vfo->bandwidth / 2.0);
        double vfoMaxFreq = _vfo->centerOffset + (_vfo->bandwidth / 2.0);
        double vfoMaxSizeFreq = _vfo->centerOffset + _vfo->bandwidth;
        int vfoMinSideOffset = std::clamp<int>(((vfoMinSizeFreq / (m_tuning.span() / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize);
        // Clamped to rawFFTSize - 1: both are used as inclusive indices below,
        // unlike the side offsets which are only exclusive loop bounds.
        int vfoMinOffset = std::clamp<int>(((vfoMinFreq / (m_tuning.span() / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize - 1);
        int vfoMaxOffset = std::clamp<int>(((vfoMaxFreq / (m_tuning.span() / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize - 1);
        int vfoMaxSideOffset = std::clamp<int>(((vfoMaxSizeFreq / (m_tuning.span() / 2.0)) * (double)(rawFFTSize / 2)) + (rawFFTSize / 2), 0, rawFFTSize);

        double avg = 0;
        float max = -INFINITY;
        int avgCount = 0;

        // Calculate Left average
        for (int i = vfoMinSideOffset; i < vfoMinOffset; i++) {
            avg += fftLine[i];
            avgCount++;
        }

        // Calculate Right average
        for (int i = vfoMaxOffset + 1; i < vfoMaxSideOffset; i++) {
            avg += fftLine[i];
            avgCount++;
        }

        // A VFO spanning the whole sampled band (or clamped against both FFT
        // edges) leaves no out-of-band bins, so there is no noise reference and
        // SNR is undefined. Report no info rather than dividing by zero: a NaN
        // here poisons the caller's rolling noise window for LEVEL_HOLD_FRAMES.
        if (avgCount == 0) { return false; }
        avg /= (double)(avgCount);

        // Calculate max
        for (int i = vfoMinOffset; i <= vfoMaxOffset; i++) {
            if (fftLine[i] > max) { max = fftLine[i]; }
        }

        strength = max;
        snr = max - avg;

        return true;
    }

    void WaterFall::updateWaterfallFb(bool discardTexture) {
        // Let an active pass reach the oldest rows during continuous changes.
        // A follow-up pass catches any rows already projected with old settings.
        if (!discardTexture && projectedRows < history.size()) {
            reprojectAgain = projectedRows > 0;
            return;
        }
        projectedRows = 0;
        reprojectAgain = false;
        if (discardTexture) {
            std::fill(textureFreshRows.begin(), textureFreshRows.end(), 0);
            std::fill(textureRows.begin(), textureRows.end(), TextureRow{});
        }
    }

    void WaterFall::projectWaterfallHistory() {
        if (projectedRows >= history.size()) {
            if (!reprojectAgain) { return; }
            projectedRows = 0;
            reprojectAgain = false;
        }

        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + std::chrono::milliseconds(1);
        const int end = std::min(history.size(), projectedRows + 16);
        const int bins = getRawFFTSize();
        const double offsetRatio = viewOffset / (m_tuning.span() / 2.0);
        const int drawDataSize = (viewBandwidth / m_tuning.span()) * bins;
        const int drawDataStart = ((double)bins / 2.0) * (offsetRatio + 1) - (drawDataSize / 2);
        do {
            doZoom(drawDataStart, drawDataSize, bins, dataWidth, history.row(projectedRows), projectionScratch.data());
            colorWaterfallRow(history.slot(projectedRows), projectionScratch.data());
            ++projectedRows;
        } while (projectedRows < end && Clock::now() < deadline);
        waterfallUpdate = true;
    }

    void WaterFall::colorWaterfallRow(int slot, const float* spectrum) {
        textureFreshRows[slot] = 0;
        projectedTextureRows[slot] = {(viewOffset - viewBandwidth / 2.0) / m_tuning.span(),
                                      viewBandwidth / m_tuning.span()};
        uint32_t* row = waterfallFb.get() + size_t(slot) * dataWidth;
        const float range = waterfallMax - waterfallMin;
        for (int x = 0; x < dataWidth; ++x) {
            const float fraction = range > 0 ? std::clamp((spectrum[x] - waterfallMin) / range, 0.0f, 1.0f) : 0.0f;
            row[x] = waterfallPallet[int(fraction * (WATERFALL_RESOLUTION - 1))];
        }
    }

    float WaterFall::bandPlanHeight() const { return ImGui::CalcTextSize("0").y * 2.5f; }

    void WaterFall::drawBandPlan() {
        int count = bandplan->bands.size();
        double horizScale = (double)dataWidth / viewBandwidth;
        double start, end, center, aPos, bPos, cPos, width;
        ImVec2 txtSz;
        bool startVis, endVis;
        uint32_t color, colorTrans;

        const float height = bandPlanHeight();
        float bpBottom;

        if (bandPlanPos == BANDPLAN_POS_BOTTOM) {
            bpBottom = fftAreaMax.y;
        }
        else {
            bpBottom = fftAreaMin.y + height + 1;
        }


        for (int i = 0; i < count; i++) {
            start = bandplan->bands[i].start;
            end = bandplan->bands[i].end;
            if (start < lowerFreq() && end < lowerFreq()) {
                continue;
            }
            if (start > upperFreq() && end > upperFreq()) {
                continue;
            }
            startVis = (start > lowerFreq());
            endVis = (end < upperFreq());
            start = std::clamp<double>(start, lowerFreq(), upperFreq());
            end = std::clamp<double>(end, lowerFreq(), upperFreq());
            center = (start + end) / 2.0;
            aPos = fftAreaMin.x + ((start - lowerFreq()) * horizScale);
            bPos = fftAreaMin.x + ((end - lowerFreq()) * horizScale);
            cPos = fftAreaMin.x + ((center - lowerFreq()) * horizScale);
            width = bPos - aPos;
            txtSz = ImGui::CalcTextSize(bandplan->bands[i].name.c_str());
            if (bandplan::colorTable.find(bandplan->bands[i].type.c_str()) != bandplan::colorTable.end()) {
                color = bandplan::colorTable[bandplan->bands[i].type].colorValue;
                colorTrans = bandplan::colorTable[bandplan->bands[i].type].transColorValue;
            }
            else {
                color = IM_COL32(255, 255, 255, 255);
                colorTrans = IM_COL32(255, 255, 255, 100);
            }
            if (aPos <= fftAreaMin.x) {
                aPos = fftAreaMin.x + 1;
            }
            if (bPos <= fftAreaMin.x) {
                bPos = fftAreaMin.x + 1;
            }
            if (width >= 1.0) {
                window->DrawList->AddRectFilled(ImVec2(roundf(aPos), bpBottom - height),
                                                ImVec2(roundf(bPos), bpBottom), colorTrans);
                if (startVis) {
                    window->DrawList->AddLine(ImVec2(roundf(aPos), bpBottom - height - 1),
                                              ImVec2(roundf(aPos), bpBottom - 1), color, style::lineWidth());
                }
                if (endVis) {
                    window->DrawList->AddLine(ImVec2(roundf(bPos), bpBottom - height - 1),
                                              ImVec2(roundf(bPos), bpBottom - 1), color, style::lineWidth());
                }
            }
            if (txtSz.x <= width) {
                window->DrawList->AddText(ImVec2(cPos - (txtSz.x / 2.0), bpBottom - (height / 2.0f) - (txtSz.y / 2.0f)),
                                          IM_COL32(255, 255, 255, 255), bandplan->bands[i].name.c_str());
            }
        }
    }

    void WaterFall::updateWaterfallTexture() {
        // The GL texture keeps physical ring order. Upload only dirty spans
        // within the newest projected rows. The draw call handles the wrap.
        if (projectedRows == 0) { return; }
        glBindTexture(GL_TEXTURE_2D, textureId);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        if (textureWidth != dataWidth || textureHeight != waterfallHeight) {
            // Linear filtering smooths rows stretched or squeezed across
            // the view. drawWaterfall() keeps each run's vertical samples
            // between its first and last texel centres, so runs do not blend
            // into each other. Clamping does the same horizontally.
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, dataWidth, waterfallHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            textureWidth = dataWidth;
            textureHeight = waterfallHeight;
        }

        constexpr int uploadBytes = 512 * 1024;
        int rowsLeft = std::max(1, uploadBytes / int(sizeof(uint32_t)) / dataWidth);
        int callsLeft = 4;
        int age = 0;
        while (age < projectedRows) {
            const int slot = history.slot(age);
            if (textureFreshRows[slot]) {
                ++age;
                continue;
            }
            if (!rowsLeft || !callsLeft) { break; }

            const int limit = std::min({ waterfallHeight - slot, projectedRows - age, rowsLeft });
            int count = 1;
            while (count < limit && !textureFreshRows[slot + count]) { ++count; }
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, slot, dataWidth, count, GL_RGBA, GL_UNSIGNED_BYTE,
                            waterfallFb.get() + size_t(slot) * dataWidth);
            std::fill_n(textureFreshRows.begin() + slot, count, 1);
            std::copy_n(projectedTextureRows.begin() + slot, count, textureRows.begin() + slot);
            rowsLeft -= count;
            --callsLeft;
            age += count;
        }
        waterfallUpdate = age < projectedRows;
    }

    void WaterFall::onPositionChange() {
        // Nothing to see here...
    }

    void WaterFall::onResize() {
        // Keep geometry and ring slots consistent with getFFTBuffer()/pushFFT().
        // Lock order: buf_mtx -> latestFFTMtx -> smoothingBufMtx.
        std::lock_guard<std::recursive_mutex> lck0(buf_mtx);
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        std::lock_guard<std::mutex> lck2(smoothingBufMtx);
        // return if widget is too small
        if (widgetSize.x < style::dp(100.0f) || widgetSize.y < style::dp(100.0f)) {
            return;
        }

        int nextHeight = waterfallHeight;
        int nextFFTHeight = widgetSize.y - style::scale(50.0f);
        int effectiveSplit = newFFTAreaHeight;
        if (waterfallVisible) {
            effectiveSplit = style::clampSplit(FFTAreaHeight, widgetSize.y, 150.0f, 50.0f);
            nextFFTHeight = effectiveSplit - style::scale(50.0f);
            nextHeight = std::max(0, int(widgetSize.y) - effectiveSplit - 2);
        }
        const int nextWidth = widgetSize.x - style::scale(60.0f);
        const bool widthChanged = nextWidth != dataWidth;
        const bool heightChanged = nextHeight != waterfallHeight;
        const bool resizePixels = nextHeight > 0 && (widthChanged || heightChanged || !waterfallFb);

        // Allocate replacements before publishing either geometry or ring slots.
        using TraceBuffer = std::unique_ptr<float, decltype(&dsp::buffer::free)>;
        TraceBuffer nextTrace(nullptr, dsp::buffer::free);
        TraceBuffer nextHold(nullptr, dsp::buffer::free);
        TraceBuffer nextSmoothing(nullptr, dsp::buffer::free);
        std::vector<float> nextScratch;
        std::unique_ptr<uint32_t[]> nextPixels;
        std::vector<uint8_t> nextFreshRows;
        std::vector<TextureRow> nextProjectedRows, nextTextureRows;
        if (widthChanged) {
            nextTrace.reset(dsp::buffer::alloc<float>(nextWidth));
            nextHold.reset(dsp::buffer::alloc<float>(nextWidth));
            std::fill_n(nextTrace.get(), nextWidth, -1000.0f);
            std::fill_n(nextHold.get(), nextWidth, -1000.0f);
            if (fftSmoothing) {
                nextSmoothing.reset(dsp::buffer::alloc<float>(nextWidth));
                std::fill_n(nextSmoothing.get(), nextWidth, -1000.0f);
            }
            nextScratch.resize(nextWidth);
        }
        if (resizePixels) {
            nextPixels.reset(new uint32_t[size_t(nextWidth) * nextHeight]);
            nextFreshRows.resize(nextHeight);
            nextProjectedRows.resize(nextHeight);
            nextTextureRows.resize(nextHeight);
        }
        if (heightChanged) {
            history.resize(std::max(1, nextHeight));
        }
        if (widthChanged) {
            nextTrace.reset(std::exchange(latestFFT, nextTrace.release()));
            nextHold.reset(std::exchange(latestFFTHold, nextHold.release()));
            nextSmoothing.reset(std::exchange(smoothingBuf, nextSmoothing.release()));
            projectionScratch.swap(nextScratch);
            latestFFTTime = {};
        }
        if (resizePixels) {
            waterfallFb.swap(nextPixels);
            textureFreshRows.swap(nextFreshRows);
            projectedTextureRows.swap(nextProjectedRows);
            textureRows.swap(nextTextureRows);
        }
        dataWidth = nextWidth;
        waterfallHeight = nextHeight;
        fftHeight = nextFFTHeight;
        newFFTAreaHeight = effectiveSplit;

        // Whole-pixel area anchors: everything below (grid, trace, axes, the
        // waterfall texture) is placed relative to these.
        fftAreaMin = ImVec2(widgetPos.x + (float)style::scale(50.0f), widgetPos.y + (float)style::scale(9.0f));
        fftAreaMax = ImVec2(fftAreaMin.x + dataWidth, fftAreaMin.y + fftHeight + 1);

        freqAreaMin = ImVec2(fftAreaMin.x, fftAreaMax.y + 1);
        freqAreaMax = ImVec2(fftAreaMax.x, fftAreaMax.y + (float)style::scale(40.0f));

        wfMin = ImVec2(fftAreaMin.x, freqAreaMax.y + 1);
        wfMax = ImVec2(fftAreaMin.x + dataWidth, wfMin.y + waterfallHeight);

        // Use style::baseFont directly — GImGui->Font is stale when onResize() is called
        // from setFFTHeight() during a scale change (before NewFrame() restores it).
        {
            float tw = style::baseFont->CalcTextSizeA(style::baseFont->FontSize, FLT_MAX, 0.0f, "000.000").x;
            float th = style::baseFont->CalcTextSizeA(style::baseFont->FontSize, FLT_MAX, 0.0f, "000.000").y;
            maxHSteps = dataWidth / (tw + style::dp(10.0f));
            maxVSteps = fftHeight / th;
        }

        range = findBestRange(viewBandwidth, maxHSteps);
        vRange = findBestRange(fftMax - fftMin, maxVSteps);

        if (resizePixels || heightChanged) { updateWaterfallFb(true); }
        updateAllVFOs();
    }

    void WaterFall::placeLabels() {
        gui::SpectrumLabels::Geometry geometry{ fftAreaMin.x, fftAreaMin.y, fftAreaMax.x, fftAreaMax.y };
        if (bandplan != NULL && bandplanVisible) {
            (bandPlanPos == BANDPLAN_POS_TOP ? geometry.topInset : geometry.bottomInset) = bandPlanHeight() + 1;
        }
        geometry.textHeight = ImGui::GetTextLineHeight();
        geometry.view = { lowerFreq(), upperFreq() };
        m_labels->layout(geometry, [](const std::string& text) { return ImGui::CalcTextSize(text.c_str()).x; });
    }

    void WaterFall::drawLabels() {
        const ImU32 tunedColor = IM_COL32(0xFB, 0xAF, 0x00, 255);
        const VfoTuning* selected = m_tuning.findVfo(m_tuning.selectedVfo());
        const double tuned = getCenterFrequency() + (selected ? selected->offset() : 0.0);

        ImDrawList* list = window->DrawList;
        list->PushClipRect(fftAreaMin, fftAreaMax, true);
        for (const auto& place : m_labels->placements()) {
            const auto& label = place.layer->labels()[place.index];
            const auto& style = place.layer->style();
            const ImVec2 min(place.left, place.top);
            const ImVec2 max(place.right, place.bottom);
            list->AddLine(ImVec2(place.line, style.top ? place.bottom : fftAreaMin.y),
                          ImVec2(place.line, style.top ? fftAreaMax.y : place.top), label.color);
            if (style.filled) {
                const bool mark = style.markTuned && std::abs(tuned - label.frequency) < 1.0;
                list->AddRectFilledMultiColor(min, max, label.color, label.color, mark ? tunedColor : label.color, label.color);
            }
            list->AddText(ImVec2(place.text, place.top), style.filled ? IM_COL32(0, 0, 0, 255) : label.color, label.text.c_str());
        }
        list->PopClipRect();
    }

    void WaterFall::draw() {
        if (!m_labels) {
            drawContents();
            return;
        }
        // The layers' callbacks run outside of the locks.
        m_labels->prepare({ lowerFreq(), upperFreq() });
        drawContents();
        m_labels->dispatchClick();
        if (const auto tooltip = m_labels->tooltip()) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(tooltip->title.c_str());
            ImGui::Separator();
            for (const auto& line : tooltip->lines) { ImGui::TextUnformatted(line.c_str()); }
            ImGui::EndTooltip();
        }
    }

    void WaterFall::drawContents() {
        std::lock_guard<std::recursive_mutex> lock(buf_mtx);
        window = GetCurrentWindow();

        widgetPos = ImGui::GetWindowContentRegionMin();
        widgetEndPos = ImGui::GetWindowContentRegionMax();
        widgetPos.x += window->Pos.x;
        widgetPos.y += window->Pos.y;
        widgetEndPos.x += window->Pos.x - 4; // Padding
        widgetEndPos.y += window->Pos.y;
        // Snap to whole pixels: a fractional origin would put every derived
        // line, the FFT trace and the waterfall texture on half-pixel
        // boundaries, blurring them at fractional UI scales.
        widgetPos = ImVec2(floorf(widgetPos.x), floorf(widgetPos.y));
        widgetEndPos = ImVec2(floorf(widgetEndPos.x), floorf(widgetEndPos.y));
        widgetSize = ImVec2(widgetEndPos.x - widgetPos.x, widgetEndPos.y - widgetPos.y);

        if (selectedVFO == "" && vfos.size() > 0) {
            selectFirstVFO();
        }

        if (widgetPos.x != lastWidgetPos.x || widgetPos.y != lastWidgetPos.y) {
            lastWidgetPos = widgetPos;
            onPositionChange();
        }
        // Force a layout recompute on scale changes: onContentScaleChanged()
        // triggers setFFTHeight() -> onResize() pre-frame with stale widgetPos,
        // and draw()'s size check can miss transitions where the widget pixel
        // size happens to stay the same across a scale change.
        uint64_t currentScaleEpoch = style::scaleEpoch();
        if (widgetSize.x != lastWidgetSize.x || widgetSize.y != lastWidgetSize.y || currentScaleEpoch != lastScaleEpoch) {
            lastWidgetSize = widgetSize;
            lastScaleEpoch = currentScaleEpoch;
            onResize();
        }

        // Compute the pill's visibility and position once so drawing and input
        // handling cannot drift apart.
        bool fftResizePillVisible = style::touchStyle && waterfallVisible;
        ImVec2 fftResizePillCenter;
        if (fftResizePillVisible) {
            fftResizePillCenter = ImVec2(fftAreaMin.x + (float)dataWidth * 0.75f,
                                        widgetPos.y + newFFTAreaHeight);
        }

        //window->DrawList->AddRectFilled(widgetPos, widgetEndPos, IM_COL32( 0, 0, 0, 255 ));
        ImU32 bg = ImGui::ColorConvertFloat4ToU32(gui::themeManager.waterfallBg);
        window->DrawList->AddRectFilled(widgetPos, widgetEndPos, bg);
        window->DrawList->AddRect(widgetPos, widgetEndPos, IM_COL32(50, 50, 50, 255), 0.0, 0, style::lineWidth());
        window->DrawList->AddLine(ImVec2(widgetPos.x, freqAreaMax.y), ImVec2(widgetPos.x + widgetSize.x, freqAreaMax.y), IM_COL32(50, 50, 50, 255), style::lineWidth());

        // A first press on an unselected VFO only changes the selection. Keep
        // the whole waterfall inert until that press is released, including
        // overlay input handlers and the wheel/key handling in main_window.
        // Do this outside the hover test so a release that happens after the
        // pointer leaves the waterfall still terminates the gesture.
        if (vfoSelect && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            vfoSelect = false;
        }
        // Drags too: after a release elsewhere, a finger can press the spectrum
        // again without a frame that hovers it first.
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            if (fftResizeSelect) {
                FFTAreaHeight = newFFTAreaHeight;
                onResize();
#ifdef __ANDROID__
                backend::hapticTick();
#endif
            }
            fftResizeSelect = false;
            freqScaleSelect = false;
            vfoBorderSelect = false;
            lastDrag = 0;
        }

        // What the input can change of the labels' geometry.
        const auto labelArea = [this] {
            return std::array<double, 6>{ fftAreaMin.x, fftAreaMin.y, fftAreaMax.x, fftAreaMax.y, lowerFreq(), upperFreq() };
        };
        std::array<double, 6> labelsPlacedFor{};

        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_None) &&
            !gui::mainWindow.lockWaterfallControls && !vfoSelect)
        {
            inputHandled = false;
            InputHandlerArgs args;
            args.fftRectMin = fftAreaMin;
            args.fftRectMax = fftAreaMax;
            args.freqScaleRectMin = freqAreaMin;
            args.freqScaleRectMax = freqAreaMax;
            args.waterfallRectMin = wfMin;
            args.waterfallRectMax = wfMax;
            args.lowFreq = lowerFreq();
            args.highFreq = upperFreq();
            args.freqToPixelRatio = (double)dataWidth / viewBandwidth;
            args.pixelToFreqRatio = viewBandwidth / (double)dataWidth;
            onInputProcess.emit(args);
            if (m_labels && !inputHandled) {
                placeLabels();
                labelsPlacedFor = labelArea();
                const ImVec2 mouse = ImGui::GetMousePos();
                inputHandled = m_labels->pointer(mouse.x, mouse.y, ImGui::IsMouseClicked(ImGuiMouseButton_Left),
                                                 ImGui::IsMouseDown(ImGuiMouseButton_Left));
            }
            if (!inputHandled) { processInputs(fftResizePillVisible, fftResizePillCenter); }
        }
        else {
            // These are only recomputed inside processInputs(), which just got
            // skipped. Without this reset they keep whatever value the last
            // hovered frame left behind (a fast mouse exit can leave them
            // true), and main_window's wheel/arrow-key tuning keeps firing
            // while the cursor is over the menu or another window.
            mouseInFFTResize = false;
            mouseInFreq = false;
            mouseInFFT = false;
            mouseInWaterfall = false;
            fftResizePending = false;
            if (m_labels) { m_labels->pointerAway(ImGui::IsMouseDown(ImGuiMouseButton_Left)); }
        }

        updateAllVFOs(true);

        drawFFT();
        if (m_labels) {
            // The input may have moved the view.
            if (labelsPlacedFor != labelArea()) { placeLabels(); }
            drawLabels();
        }
        if (waterfallVisible) {
            drawWaterfall();
        }
        drawVFOs();
        if (bandplan != NULL && bandplanVisible) {
            drawBandPlan();
        }

        // FFT/waterfall divider drag handle: the fat touch target that grabs on
        // touch-down (see processInputs). Drawn last so it sits on top of the
        // freq scale and the waterfall; the dark backing keeps it readable.
        if (fftResizePillVisible) {
            float halfW = style::dp(16.0f) + (fftResizeSelect ? style::dp(4.0f) : 0.0f);
            float halfH = style::dp(fftResizeSelect ? 6.0f : 4.5f);
            float pad = style::dp(2.0f);
            window->DrawList->AddRectFilled(ImVec2(fftResizePillCenter.x - halfW - pad, fftResizePillCenter.y - halfH - pad),
                                            ImVec2(fftResizePillCenter.x + halfW + pad, fftResizePillCenter.y + halfH + pad),
                                            IM_COL32(0, 0, 0, 120), halfH + pad);
            window->DrawList->AddRectFilled(ImVec2(fftResizePillCenter.x - halfW, fftResizePillCenter.y - halfH),
                                            ImVec2(fftResizePillCenter.x + halfW, fftResizePillCenter.y + halfH),
                                            fftResizeSelect ? ImGui::GetColorU32(ImGuiCol_SeparatorActive) : IM_COL32(210, 210, 210, 200), halfH);
        }

    }

    float* WaterFall::getFFTBuffer() {
        std::unique_lock<std::recursive_mutex> lock(buf_mtx);
        const int bins = getRawFFTSize();
        if (bins <= 0) { return nullptr; }
        float* row = (waterfallVisible && waterfallHeight > 0)
            ? history.append(bins)
            : history.overwriteNewest(bins);
        if (row) { lock.release(); } // pushFFT() unlocks after publishing this row.
        return row;
    }

    void WaterFall::pushFFT() {
        std::lock_guard<std::recursive_mutex> bufferLock(buf_mtx, std::adopt_lock);
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        latestFFTTime = std::chrono::steady_clock::now();
        const int bins = getRawFFTSize();
        double offsetRatio = viewOffset / (m_tuning.span() / 2.0);
        int drawDataSize = (viewBandwidth / m_tuning.span()) * bins;
        int drawDataStart = (((double)bins / 2.0) * (offsetRatio + 1)) - (drawDataSize / 2);
        const float* latest = history.latest();
        doZoom(drawDataStart, drawDataSize, bins, dataWidth, latest, latestFFT);

        if (waterfallVisible && waterfallHeight > 0) {
            textureRows[history.slot(0)] = {};
            colorWaterfallRow(history.slot(0), latestFFT);
            // Pushing a new row extends the contiguous set of projected rows.
            projectedRows = std::min(projectedRows + 1, history.size());
            waterfallUpdate = true;
        }

        // Apply smoothing if enabled
        if (fftSmoothing && smoothingBuf != NULL) {
            std::lock_guard<std::mutex> lck2(smoothingBufMtx);
            volk_32f_s32f_multiply_32f(latestFFT, latestFFT, fftSmoothingAlpha, dataWidth);
            volk_32f_s32f_multiply_32f(smoothingBuf, smoothingBuf, fftSmoothingBeta, dataWidth);
            volk_32f_x2_add_32f(smoothingBuf, latestFFT, smoothingBuf, dataWidth);
            memcpy(latestFFT, smoothingBuf, dataWidth * sizeof(float));
        }

        if (selectedVFO != "" && vfos.size() > 0) {
            // Reset the peak hold when the VFO selection changes, so the new
            // VFO doesn't inherit the previous VFO's peak
            if (selectedVFO != levelHistoryVFO) {
                levelHistoryVFO = selectedVFO;
                levelHistoryPos = 0;
                levelHistoryCount = 0;
            }

            float newLevel = -INFINITY;
            float newSNR = NAN;
            WaterfallVFO* const sel = getSelectedVFO();
            bool infoValid = sel && calculateVFOSignalInfo(latest, sel, newLevel, newSNR);

            if (infoValid && std::isfinite(newLevel)) {
                selectedVFOLevel = newLevel;

                // Rolling window over the last LEVEL_HOLD_FRAMES FFT frames: hold
                // the peak in-band level, average the out-of-VFO-subband noise
                // floor over the same window, and report SNR as the held peak
                // over that averaged noise (dB difference = linear ratio).
                float newNoise = newLevel - newSNR; // out-of-band average (dB)
                levelHistory[levelHistoryPos] = newLevel;
                noiseHistory[levelHistoryPos] = newNoise;
                levelHistoryPos = (levelHistoryPos + 1) % LEVEL_HOLD_FRAMES;
                levelHistoryCount = std::min<int>(levelHistoryCount + 1, LEVEL_HOLD_FRAMES);
                float maxLevel = -INFINITY;
                float noiseSum = 0.0f;
                for (int i = 0; i < levelHistoryCount; i++) {
                    maxLevel = std::max<float>(maxLevel, levelHistory[i]);
                    noiseSum += noiseHistory[i];
                }
                selectedVFOLevelMax = maxLevel;
                selectedVFOSNR = maxLevel - (noiseSum / (float)levelHistoryCount);
            }
            else {
                // No usable FFT data: blank the meter instead of showing stale
                // values, and drop the history so values don't merge across a gap
                levelHistoryPos = 0;
                levelHistoryCount = 0;
                selectedVFOLevel = -INFINITY;
                selectedVFOLevelMax = -INFINITY;
                selectedVFOSNR = NAN;
            }
        }

        // If FFT hold is enabled, update it
        if (fftHold && latestFFTHold != NULL) {
            for (int i = 1; i < dataWidth; i++) {
                latestFFTHold[i] = std::max<float>(latestFFT[i], latestFFTHold[i] - fftHoldSpeed);
            }
        }

    }

    void WaterFall::updatePallette(float colors[][3], int colorCount) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        for (int i = 0; i < WATERFALL_RESOLUTION; i++) {
            int lowerId = floorf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            int upperId = ceilf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            lowerId = std::clamp<int>(lowerId, 0, colorCount - 1);
            upperId = std::clamp<int>(upperId, 0, colorCount - 1);
            float ratio = (((float)i / (float)WATERFALL_RESOLUTION) * colorCount) - lowerId;
            float r = (colors[lowerId][0] * (1.0 - ratio)) + (colors[upperId][0] * (ratio));
            float g = (colors[lowerId][1] * (1.0 - ratio)) + (colors[upperId][1] * (ratio));
            float b = (colors[lowerId][2] * (1.0 - ratio)) + (colors[upperId][2] * (ratio));
            waterfallPallet[i] = ((uint32_t)255 << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
        }
        updateWaterfallFb();
    }

    void WaterFall::updatePalletteFromArray(const float* colors, int colorCount) {
        // A color map that failed to load is empty; keep the current palette
        // instead of indexing a null array (and clamping to an empty range).
        if (!colors || colorCount <= 0) {
            flog::error("Ignoring an empty waterfall color map");
            return;
        }
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        for (int i = 0; i < WATERFALL_RESOLUTION; i++) {
            int lowerId = floorf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            int upperId = ceilf(((float)i / (float)WATERFALL_RESOLUTION) * colorCount);
            lowerId = std::clamp<int>(lowerId, 0, colorCount - 1);
            upperId = std::clamp<int>(upperId, 0, colorCount - 1);
            float ratio = (((float)i / (float)WATERFALL_RESOLUTION) * colorCount) - lowerId;
            float r = (colors[(lowerId * 3) + 0] * (1.0 - ratio)) + (colors[(upperId * 3) + 0] * (ratio));
            float g = (colors[(lowerId * 3) + 1] * (1.0 - ratio)) + (colors[(upperId * 3) + 1] * (ratio));
            float b = (colors[(lowerId * 3) + 2] * (1.0 - ratio)) + (colors[(upperId * 3) + 2] * (ratio));
            waterfallPallet[i] = ((uint32_t)255 << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
        }
        updateWaterfallFb();
    }

    // Collect the raw FFT bins of the currently-visible span (current zoom/pan)
    // into `out`, excluding the device band edges and the DC/LO notch, so the
    // range estimators see only the meaningful noise+signal population.
    //
    // Estimating from the RAW line (not the max-downsampled display FFT) avoids
    // the upward bias that max-selection downsampling introduces when zoomed
    // out. Coordinates: the raw FFT is DC-centered (a (-1)^n factor is folded into
    // the FFT window, see iq_frontend.cpp), so DC is at N/2 and the +-Fs/2 band
    // edges are at 0 and N. Both exclusion zones are device-absolute and then
    // intersected with the visible window, so a zoom into a clean interior
    // slice keeps all of it, while a full-zoom-out drops the roll-off edges and
    // the center spike (matching the SDR Console / gqrx heuristics).
    //
    // Pooling several lines gives the one-shot a steadier estimate and rejects
    // a transient whole-band burst at the click instant: the burst's elevated
    // bins sort into the upper part of the pool, so a low quantile stays on the
    // good lines. Takes buf_mtx, which guards history and
    // geometry (documented lock order buf_mtx -> latestFFTMtx, so this outermost
    // lock is safe and lets us read the newest line without racing the DSP
    // write). Returns false if too few bins survive.
    bool WaterFall::collectAutorangeBins(std::vector<float>& out, int lines) {
        // The band-edge and DC/LO exclusions are contiguous index ranges, not
        // per-bin predicates, so resolve them to at most two surviving segments.
        // All the boundary math is derived here, before taking buf_mtx: it
        // depends only on the view geometry (GUI-thread-owned, so stable in this
        // GUI-thread call) and rawFFTSize. The lock then holds for essentially
        // just the memcpy.
        //
        // The FFT size can change while computing offsets. Recheck it under
        // the lock before copying so the offsets always match the saved rows.
        int N = getRawFFTSize();
        if (N <= 0 || m_tuning.span() <= 0.0) { return false; }

        // Visible span in raw-bin coordinates (identical to pushFFT).
        double offsetRatio = viewOffset / (m_tuning.span() / 2.0);
        int drawDataSize = (int)((viewBandwidth / m_tuning.span()) * N);
        int drawDataStart = (int)(((double)N / 2.0) * (offsetRatio + 1)) - (drawDataSize / 2);
        int visStart = std::clamp<int>(drawDataStart, 0, N);
        int visEnd = std::clamp<int>(drawDataStart + drawDataSize, 0, N);
        if (visStart >= visEnd) { return false; }

        // Device band-edge zones (anti-alias roll-off): 15% per side. Keep
        // [edgeLo, edgeHi); intersect with the visible window to get [a, b).
        const double EDGE_FRACTION = 0.15;
        int edgeLo = (int)(EDGE_FRACTION * N);  // [0, edgeLo)  = -Fs/2 edge
        int edgeHi = N - edgeLo;                // [edgeHi, N)  = +Fs/2 edge
        int a = std::max(visStart, edgeLo);
        int b = std::min(visEnd, edgeHi);

        // DC/LO notch at center (N/2): +-250 Hz, capped at 5% of the visible
        // span so it can't dominate a narrowband source or an extreme zoom.
        const double CENTER_NOTCH_BANDWIDTH = 250.0; // Hz, half-width
        double hzPerBin = m_tuning.span() / (double)N;
        double notchHz = std::min(CENTER_NOTCH_BANDWIDTH, 0.05 * viewBandwidth);
        int notchHalf = (int)(notchHz / hzPerBin);
        int dcLo = (N / 2) - notchHalf;
        int dcHi = (N / 2) + notchHalf;

        // [dcLo, dcHi] inclusive is cut out of [a, b), leaving the bins below the
        // notch (segment 1) and above it (segment 2). The clamps collapse the
        // degenerate cases: a notch outside [a, b) leaves the whole interior in
        // one segment, a notch covering it leaves none. Lengths floored at 0 so
        // an empty segment contributes nothing; all offsets stay within [0, N].
        int seg1Lo = a;
        int len1 = std::max(0, std::min(b, dcLo) - a);
        int seg2Lo = std::max(a, dcHi + 1);
        int len2 = std::max(0, b - seg2Lo);
        int perLine = len1 + len2;
        if (perLine <= 0) { return false; }

        {
            std::lock_guard<std::recursive_mutex> lck(buf_mtx);
            if (history.size() == 0 || getRawFFTSize() != N) { return false; }
            int nLines = std::clamp(lines, 1, history.size());
            size_t total = (size_t)perLine * nLines;
            // resize (not reserve) so out.size() is exactly the copied count -- a
            // prior larger call must not leave a stale tail for the caller's
            // nth_element. Grows only past capacity, so the pooled buffer keeps
            // the steady-state path allocation-free.
            out.resize(total);
            for (int l = 0; l < nLines; l++) {
                const float* line = history.row(l);
                float* dst = out.data() + (size_t)l * perLine;
                if (len1 > 0) { memcpy(dst, &line[seg1Lo], len1 * sizeof(float)); dst += len1; }
                if (len2 > 0) { memcpy(dst, &line[seg2Lo], len2 * sizeof(float)); }
            }
        }

        // Reject the sentinel / non-finite values (nothing real sits below
        // -200 dBFS). Compact in place, unlocked; a no-op on a live band.
        out.erase(std::remove_if(out.begin(), out.end(),
                      [](float v) { return !(std::isfinite(v) && v > -200.0f); }),
                  out.end());
        // Too few bins to trust (e.g. zoomed onto pure roll-off): bail so the
        // caller keeps the previous range.
        return out.size() >= 64;
    }

    // Estimate just the noise floor (the bottom of the display window) from the
    // visible raw bins. The span/top is left to the user's Range. Reuses the
    // member output buffer (collectAutorangeBins resize()s it, keeping capacity)
    // so the periodic sticky path doesn't alloc/free a ~65k-float vector every
    // call.
    bool WaterFall::getAutorangeRef(float& refDb, int lines) {
        std::vector<float>& vals = autorangeVals;
        if (!collectAutorangeBins(vals, lines)) { return false; }

        // Robust low quantile instead of the raw minimum: raw min chases single
        // downward noise excursions. nth_element is O(n) vs O(n log n) for a
        // full sort, which matters on a ~65k-bin raw line.
        size_t k = (size_t)(0.30 * (vals.size() - 1));
        std::nth_element(vals.begin(), vals.begin() + k, vals.end());
        float floorDb = vals[k];
        // Place the floor 8 dB above the window bottom so noise sits just off
        // the darkest color instead of pure black.
        refDb = floorDb - 8.0f;
        return true;
    }

    // Release the pooled bin buffer. Call after a multi-line one-shot so the
    // single-line sticky path doesn't keep the 5x-larger allocation around.
    void WaterFall::freeAutorangeScratch() {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        std::vector<float>().swap(autorangeVals);
    }

    void WaterFall::setCenterFrequency(double freq) {
        m_tuning.setCenterFrequency(freq);
        updateAllVFOs();
    }

    double WaterFall::getCenterFrequency() const {
        return m_tuning.centerFrequency();
    }

    void WaterFall::setBandwidth(double bandWidth) {
        double currentRatio = viewBandwidth / m_tuning.span();
        m_tuning.setSpan(bandWidth);
        setViewBandwidth(bandWidth * currentRatio);
        for (auto const& [name, vfo] : vfos) {
            if (vfo->lowerOffset < -(bandWidth / 2)) {
                vfo->tuning.setCenterOffset(-(bandWidth / 2));
            }
            if (vfo->upperOffset > (bandWidth / 2)) {
                vfo->tuning.setCenterOffset(bandWidth / 2);
            }
        }
        updateAllVFOs();
    }

    double WaterFall::getBandwidth() {
        return m_tuning.span();
    }

    void WaterFall::setViewBandwidth(double bandWidth) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (bandWidth == viewBandwidth) {
            return;
        }
        if (abs(viewOffset) + (bandWidth / 2.0) > m_tuning.span() / 2.0) {
            if (viewOffset < 0) {
                viewOffset = (bandWidth / 2.0) - (m_tuning.span() / 2.0);
            }
            else {
                viewOffset = (m_tuning.span() / 2.0) - (bandWidth / 2.0);
            }
        }
        viewBandwidth = bandWidth;
        range = findBestRange(bandWidth, maxHSteps);
        if (_fullUpdate) { updateWaterfallFb(); };
        updateAllVFOs();
    }

    double WaterFall::getViewBandwidth() {
        return viewBandwidth;
    }

    void WaterFall::setViewOffset(double offset) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (offset == viewOffset) {
            return;
        }
        if (offset - (viewBandwidth / 2.0) < -(m_tuning.span() / 2.0)) {
            offset = (viewBandwidth / 2.0) - (m_tuning.span() / 2.0);
        }
        if (offset + (viewBandwidth / 2.0) > (m_tuning.span() / 2.0)) {
            offset = (m_tuning.span() / 2.0) - (viewBandwidth / 2.0);
        }
        viewOffset = offset;
        if (_fullUpdate) { updateWaterfallFb(); };
        updateAllVFOs();
    }

    double WaterFall::getViewOffset() {
        return viewOffset;
    }

    void WaterFall::setFFTMin(float min) {
        fftMin = min;
        vRange = findBestRange(fftMax - fftMin, maxVSteps);
    }

    float WaterFall::getFFTMin() {
        return fftMin;
    }

    void WaterFall::setFFTMax(float max) {
        fftMax = max;
        vRange = findBestRange(fftMax - fftMin, maxVSteps);
    }

    float WaterFall::getFFTMax() {
        return fftMax;
    }

    void WaterFall::setFullWaterfallUpdate(bool fullUpdate) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (_fullUpdate == fullUpdate) { return; }
        _fullUpdate = fullUpdate;
        if (_fullUpdate) { updateWaterfallFb(); }
    }

    void WaterFall::setWaterfallMin(float min) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (min == waterfallMin) {
            return;
        }
        waterfallMin = min;
        if (_fullUpdate) { updateWaterfallFb(); };
    }

    float WaterFall::getWaterfallMin() {
        return waterfallMin;
    }

    void WaterFall::setWaterfallMax(float max) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (max == waterfallMax) {
            return;
        }
        waterfallMax = max;
        if (_fullUpdate) { updateWaterfallFb(); };
    }

    float WaterFall::getWaterfallMax() {
        return waterfallMax;
    }

    void WaterFall::updateAllVFOs(bool checkRedrawRequired) {
        for (auto const& [name, vfo] : vfos) {
            if (checkRedrawRequired && !vfo->redrawRequired && vfo->drawnRevision == vfo->tuning.revision()) { continue; }
            vfo->updateDrawingVars(viewBandwidth, dataWidth, viewOffset, widgetPos, fftHeight);
            vfo->wfRectMin = ImVec2(vfo->rectMin.x, wfMin.y);
            vfo->wfRectMax = ImVec2(vfo->rectMax.x, wfMax.y);
            vfo->wfLineMin = ImVec2(vfo->lineMin.x, wfMin.y - 1);
            vfo->wfLineMax = ImVec2(vfo->lineMax.x, wfMax.y - 1);
            float wfGrip = style::dp(2.0f);
            vfo->wfLbwSelMin = ImVec2(vfo->wfRectMin.x - wfGrip, vfo->wfRectMin.y);
            vfo->wfLbwSelMax = ImVec2(vfo->wfRectMin.x + wfGrip, vfo->wfRectMax.y);
            vfo->wfRbwSelMin = ImVec2(vfo->wfRectMax.x - wfGrip, vfo->wfRectMin.y);
            vfo->wfRbwSelMax = ImVec2(vfo->wfRectMax.x + wfGrip, vfo->wfRectMax.y);
            vfo->redrawRequired = false;
            vfo->drawnRevision = vfo->tuning.revision();
        }
    }

    void WaterFall::setRawFFTSize(int size) {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        if (getRawFFTSize() == size) { resetHistory(); return; }
        history.releaseRows();
        rawFFTSize = size;
        updateWaterfallFb(true);
    }

    void WaterFall::resetHistory() {
        std::lock_guard<std::recursive_mutex> lck(buf_mtx);
        history.clear();
        updateWaterfallFb(true);
    }

    void WaterFall::setBandPlanPos(int pos) {
        bandPlanPos = pos;
    }

    void WaterFall::setFFTHold(bool hold) {
        fftHold = hold;
        if (fftHold && latestFFTHold) {
            for (int i = 0; i < dataWidth; i++) {
                latestFFTHold[i] = -1000.0;
            }
        }
    }

    void WaterFall::setFFTHoldSpeed(float speed) {
        fftHoldSpeed = speed;
    }

    void WaterFall::setFFTSmoothing(bool enabled) {
        // Lock order must match pushFFT(): latestFFTMtx first, then
        // smoothingBufMtx. Taking them the other way round -- latestFFTMtx
        // only for the copy below -- would deadlock against an FFT frame that
        // already holds latestFFTMtx and waits on smoothingBufMtx.
        std::lock_guard<std::recursive_mutex> lck(latestFFTMtx);
        std::lock_guard<std::mutex> lck2(smoothingBufMtx);
        fftSmoothing = enabled;

        // Release first and null immediately: pushFFT() gates on
        // smoothingBuf != NULL, and dsp::buffer::alloc() throws on OOM, so a
        // freed-but-not-nulled pointer is a use-after-free waiting to happen.
        dsp::buffer::free(smoothingBuf);
        smoothingBuf = NULL;

        // If disabled, stop here
        if (!enabled) { return; }

        // Allocate and copy existing FFT into it
        smoothingBuf = dsp::buffer::alloc<float>(dataWidth);
        if (latestFFT) {
            memcpy(smoothingBuf, latestFFT, dataWidth * sizeof(float));
        }
        else {
            memset(smoothingBuf, 0, dataWidth * sizeof(float));
        }
    }

    void WaterFall::setFFTSmoothingSpeed(float speed) {
        std::lock_guard<std::mutex> lck(smoothingBufMtx);
        fftSmoothingAlpha = speed;
        fftSmoothingBeta = 1.0f - speed;
    }

    float* WaterFall::acquireLatestFFT(int& width) {
        latestFFTMtx.lock();
        if (!latestFFT) {
            latestFFTMtx.unlock();
            return NULL;
        }
        width = dataWidth;
        return latestFFT;
    }

    void WaterFall::releaseLatestFFT() {
        latestFFTMtx.unlock();
    }

    int WaterFall::tryCopyLatestFFT(float* bins, int capacity, std::chrono::steady_clock::time_point after,
                                   std::chrono::steady_clock::time_point& capturedAt) {
        std::unique_lock bufferLock(buf_mtx, std::try_to_lock);
        if (!bufferLock || latestFFTTime <= after || history.size() <= 0 || dataWidth > capacity) { return 0; }
        std::unique_lock traceLock(latestFFTMtx, std::try_to_lock);
        if (!traceLock || !latestFFT || dataWidth <= 0) { return 0; }
        std::copy_n(latestFFT, dataWidth, bins);
        capturedAt = latestFFTTime;
        return dataWidth;
    }

    void WaterfallVFO::setNotchOffset(double offset) {
        notchOffset = offset;
        redrawRequired = true;
    }

    void WaterfallVFO::setNotchVisible(bool visible) {
        notchVisible = visible;
        redrawRequired = true;
    }

    void WaterfallVFO::updateDrawingVars(double viewBandwidth, float dataWidth, double viewOffset, ImVec2 widgetPos, int fftHeight) {
        int center = roundf((((centerOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));
        int left = roundf((((lowerOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));
        int right = roundf((((upperOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));
        int notch = roundf((((notchOffset + centerOffset - viewOffset) / (viewBandwidth / 2.0)) + 1.0) * ((double)dataWidth / 2.0));

        // Check weather the line is visible
        if (left >= 0 && left < dataWidth && reference == REF_LOWER) {
            lineVisible = true;
        }
        else if (center >= 0 && center < dataWidth && reference == REF_CENTER) {
            lineVisible = true;
        }
        else if (right >= 0 && right < dataWidth && reference == REF_UPPER) {
            lineVisible = true;
        }
        else {
            lineVisible = false;
        }

        // Calculate the position of the line
        if (reference == REF_LOWER) {
            lineMin = ImVec2(gui::waterfall.fftAreaMin.x + left, gui::waterfall.fftAreaMin.y);
            lineMax = ImVec2(gui::waterfall.fftAreaMin.x + left, gui::waterfall.fftAreaMax.y - 1);
        }
        else if (reference == REF_CENTER) {
            lineMin = ImVec2(gui::waterfall.fftAreaMin.x + center, gui::waterfall.fftAreaMin.y);
            lineMax = ImVec2(gui::waterfall.fftAreaMin.x + center, gui::waterfall.fftAreaMax.y - 1);
        }
        else if (reference == REF_UPPER) {
            lineMin = ImVec2(gui::waterfall.fftAreaMin.x + right, gui::waterfall.fftAreaMin.y);
            lineMax = ImVec2(gui::waterfall.fftAreaMin.x + right, gui::waterfall.fftAreaMax.y - 1);
        }

        int _left = left;
        int _right = right;
        left = std::clamp<int>(left, 0, dataWidth - 1);
        right = std::clamp<int>(right, 0, dataWidth - 1);
        leftClamped = (left != _left);
        rightClamped = (right != _right);

        rectMin = ImVec2(gui::waterfall.fftAreaMin.x + left, gui::waterfall.fftAreaMin.y + 1);
        rectMax = ImVec2(gui::waterfall.fftAreaMin.x + right + 1, gui::waterfall.fftAreaMax.y);

        float gripSize = style::dp(2.0f);
        lbwSelMin = ImVec2(rectMin.x - gripSize, rectMin.y);
        lbwSelMax = ImVec2(rectMin.x + gripSize, rectMax.y);
        rbwSelMin = ImVec2(rectMax.x - gripSize, rectMin.y);
        rbwSelMax = ImVec2(rectMax.x + gripSize, rectMax.y);

        notchMin = ImVec2(gui::waterfall.fftAreaMin.x + notch - gripSize, gui::waterfall.fftAreaMin.y);
        notchMax = ImVec2(gui::waterfall.fftAreaMin.x + notch + gripSize, gui::waterfall.fftAreaMax.y - 1);
    }

    void WaterfallVFO::draw(ImGuiWindow* window, bool selected) {
        window->DrawList->AddRectFilled(rectMin, rectMax, color);
        if (outOfWindow) { drawOutOfWindowHatch(window->DrawList, rectMin, rectMax); }
        if (lineVisible) {
            window->DrawList->AddLine(lineMin, lineMax, selected ? IM_COL32(255, 0, 0, 255) : IM_COL32(255, 255, 0, 255), style::lineWidth());
        }

        if (notchVisible) {
            window->DrawList->AddRectFilled(notchMin, notchMax, IM_COL32(255, 0, 0, 127));
        }

        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_None) &&
            !gui::mainWindow.lockWaterfallControls && !gui::waterfall.inputHandled)
        {
            ImVec2 mousePos = ImGui::GetMousePos();
            if (rectMax.x - rectMin.x < 10) { return; }
            if (reference != REF_LOWER && !bandwidthLocked && !leftClamped) {
                if (IS_IN_AREA(mousePos, lbwSelMin, lbwSelMax)) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW); }
                else if (IS_IN_AREA(mousePos, wfLbwSelMin, wfLbwSelMax)) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                }
            }
            if (reference != REF_UPPER && !bandwidthLocked && !rightClamped) {
                if (IS_IN_AREA(mousePos, rbwSelMin, rbwSelMax)) { ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW); }
                else if (IS_IN_AREA(mousePos, wfRbwSelMin, wfRbwSelMax)) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                }
            }
        }
    };

    void WaterFall::showWaterfall() {
        std::lock_guard<std::recursive_mutex> lock(buf_mtx);
        if (waterfallVisible) { return; }
        waterfallVisible = true;
        onResize();
        history.clear();
        updateWaterfallFb(true);
    }

    void WaterFall::hideWaterfall() {
        std::lock_guard<std::recursive_mutex> lock(buf_mtx);
        if (!waterfallVisible) { return; }
        waterfallVisible = false;
        history.clear();
        onResize();
    }

    void WaterFall::setFFTHeight(int height) {
        std::lock_guard<std::recursive_mutex> lock(buf_mtx);
        FFTAreaHeight = height;
        newFFTAreaHeight = height;
        onResize();
    }

    int WaterFall::getFFTHeight() {
        return FFTAreaHeight;
    }

    void WaterFall::showBandplan() {
        bandplanVisible = true;
    }

    void WaterFall::hideBandplan() {
        bandplanVisible = false;
    }
};
