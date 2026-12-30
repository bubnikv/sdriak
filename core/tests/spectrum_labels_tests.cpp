// Labels of several modules share the rows, and a click reaches one of them.
#include "test_support.h"
#include "frameless_ui.h"

#include <core.h>
#include <gui/spectrum_labels.h>
#include <gui/style.h>

#include <future>
#include <memory>

namespace {
    using test_support::expect;
    using gui::SpectrumLabelLayer;
    using gui::SpectrumLabelRank;
    using gui::SpectrumLabels;

    // 1 Hz per pixel, 10 pixels per letter, rows of 12 pixels.
    SpectrumLabels::Geometry area() {
        SpectrumLabels::Geometry geometry{ 100, 50, 1100, 250 };
        geometry.textHeight = 10;
        geometry.view = { 5000, 6000 };
        return geometry;
    }

    void layout(SpectrumLabels& display, const SpectrumLabels::Geometry& geometry = area()) {
        display.layout(geometry, [](const std::string& text) { return 10.0f * text.size(); });
    }

    // "text@top " in drawing order.
    std::string rows(const SpectrumLabels& display) {
        std::string result;
        for (const auto& p : display.placements()) {
            result += p.layer->labels()[p.index].text + "@" + std::to_string(int(p.top)) + " ";
        }
        return result;
    }

    void expectRows(const SpectrumLabels& display, const std::string& expected, const std::string& what) {
        const auto got = rows(display);
        expect(got == expected, (what + ": " + got).c_str());
    }

    void sharedRows() {
        SpectrumLabels display;
        SpectrumLabelLayer spots(SpectrumLabelRank::Spots, display);
        spots.setLabels({ { 1, 5500, "S1", 0 }, { 2, 5700, "S2", 0 }, { 3, 4999, "low", 0 }, { 4, 6001, "high", 0 } });
        {
            // Created later, but bookmarks choose first.
            SpectrumLabelLayer bookmarks(SpectrumLabelRank::Bookmarks, display);
            bookmarks.setLabels({ { 1, 5500, "B1", 0 }, { 2, 5520, "B2", 0 } });
            layout(display);
            expectRows(display, "B1@50 B2@62 S1@74 S2@50 ", "labels of two layers");

            auto bottom = gui::SpectrumLabelStyle{};
            bottom.top = false;
            bookmarks.setStyle(bottom);
            layout(display);
            expectRows(display, "B1@240 B2@228 S1@50 S2@50 ", "layers on both sides");

            // The band plan takes the edge.
            auto geometry = area();
            geometry.topInset = 30;
            geometry.bottomInset = 20;
            layout(display, geometry);
            expectRows(display, "B1@220 B2@208 S1@80 S2@80 ", "next to the band plan");
        }
        expectRows(display, "S1@80 S2@80 ", "after a layer was destroyed");
        layout(display);
        expectRows(display, "S1@50 S2@50 ", "without the destroyed layer");
    }

    void fullRows() {
        SpectrumLabels display;
        SpectrumLabelLayer layer(SpectrumLabelRank::Spots, display);
        layer.setLabels({ { 1, 5500, "a", 0 }, { 2, 5501, "b", 0 }, { 3, 5502, "c", 0 }, { 4, 5600, "d", 0 } });
        gui::SpectrumLabelStyle style;
        style.rows = 2;
        layer.setStyle(style);
        layout(display);
        expectRows(display, "a@50 b@62 d@50 ", "a label without a free row");
        style.pileUp = true;
        layer.setStyle(style);
        layout(display);
        expectRows(display, "a@50 b@62 c@62 d@50 ", "labels piled up");

        // Never out of the FFT area.
        style.rows = 8;
        style.pileUp = false;
        layer.setStyle(style);
        auto geometry = area();
        geometry.bottom = 80;
        layout(display, geometry);
        expectRows(display, "a@50 b@62 d@50 ", "a low FFT area");
        geometry.bottom = 55;
        layout(display, geometry);
        expectRows(display, "", "an FFT area lower than a row");
    }

    // In a low area the rows of both sides meet.
    void lowArea() {
        SpectrumLabels display;
        SpectrumLabelLayer bookmarks(SpectrumLabelRank::Bookmarks, display);
        SpectrumLabelLayer spots(SpectrumLabelRank::Spots, display);
        gui::SpectrumLabelStyle style;
        style.rows = 8;
        spots.setStyle(style);
        style.top = false;
        style.rows = 1;
        bookmarks.setStyle(style);
        bookmarks.setLabels({ { 1, 5500, "B", 0 } });
        spots.setLabels({ { 1, 5500, "a", 0 }, { 2, 5500, "b", 0 }, { 3, 5500, "c", 0 }, { 4, 5500, "d", 0 }, { 5, 5700, "e", 0 } });
        auto geometry = area();
        geometry.bottom = 100; // four rows from the top; the bookmark at 90 touches the last
        layout(display, geometry);
        expectRows(display, "B@90 a@50 b@62 c@74 e@50 ", "rows of both sides");

        geometry.bottom = 120;
        geometry.bottomInset = 40; // room for two rows above the band plan
        layout(display, geometry);
        expectRows(display, "B@70 a@50 e@50 ", "above the band plan of the other side");
    }

    void horizontal() {
        SpectrumLabels display;
        SpectrumLabelLayer layer(SpectrumLabelRank::Spots, display);
        layer.setLabels({ { 1, 5500, "abcd", 0 } });
        layout(display);
        auto place = display.placements().at(0);
        expect(place.line == 600 && place.text == 580 && place.left == 575 && place.right == 625, "a centered label is misplaced");
        gui::SpectrumLabelStyle style;
        style.centered = false;
        layer.setStyle(style);
        layout(display);
        place = display.placements().at(0);
        expect(place.line == 600 && place.text == 600 && place.left == 595 && place.right == 645, "a label beside its line is misplaced");
    }

    void clicks() {
        SpectrumLabels display;
        SpectrumLabelLayer bookmarks(SpectrumLabelRank::Bookmarks, display);
        auto spots = std::make_unique<SpectrumLabelLayer>(SpectrumLabelRank::Spots, display);
        std::string log;
        bookmarks.onClick = [&](uint64_t id) { log += "b" + std::to_string(id) + " "; };
        spots->onClick = [&](uint64_t id) { log += "s" + std::to_string(id) + " "; };
        spots->onTooltip = [](uint64_t id) { return gui::SpectrumLabelTooltip{ "s" + std::to_string(id), {} }; };
        bookmarks.setLabels({ { 7, 5500, "B", 0 } });
        spots->setLabels({ { 8, 5500, "S", 0 }, { 9, 5000, "edge", 0 } });

        // One frame of the waterfall; true if the mouse belongs to a label.
        const auto frame = [&](float x, float y, bool clicked, bool down) {
            display.prepare(area().view);
            layout(display);
            const bool taken = display.pointer(x, y, clicked, down);
            display.dispatchClick();
            return taken;
        };
        const auto expectLog = [&](const char* expected, const char* what) {
            expect(log == expected, (std::string(what) + ": " + log).c_str());
            log.clear();
        };

        expect(!frame(800, 55, true, true) && !frame(600, 55, false, true), "a drag of the spectrum was taken over by a label");
        expect(!frame(600, 55, false, false), "the spectrum missed the release of its drag");
        expectLog("", "a drag of the spectrum clicked a label");
        expect(frame(600, 55, false, false), "a hovered label leaves the mouse to the spectrum");
        expect(!display.tooltip(), "a tooltip of a layer without one");
        expect(frame(600, 55, true, true), "a click on a label reached the spectrum");
        expect(frame(800, 55, false, true) && frame(800, 55, false, false), "a drag from a label reached the spectrum");
        expect(!frame(800, 55, false, false), "a label kept the mouse after the release");
        expectLog("b7 ", "a click");
        expect(frame(600, 65, true, false) && display.tooltip() && display.tooltip()->title == "s8", "a tap or its tooltip is lost");
        expectLog("s8 ", "a tap");

        // Only the part in the FFT area can be hit.
        expect(!frame(95, 55, true, true), "a label was hit outside of the FFT area");
        frame(95, 55, false, false);
        frame(105, 55, true, true);
        expectLog("s9 ", "a click at the edge");

        // Released where the waterfall gets no input.
        display.pointerAway(false);
        expect(!frame(800, 55, false, false), "a label kept the mouse after a release elsewhere");

        // The spectrum has not seen this release yet either.
        frame(800, 55, true, true);
        display.pointerAway(false);
        expect(!frame(600, 55, false, false) && frame(600, 55, false, false), "the spectrum missed a release elsewhere");

        // Of piled up labels the topmost one.
        gui::SpectrumLabelStyle style;
        style.rows = 1;
        style.pileUp = true;
        spots->setStyle(style);
        frame(600, 55, true, false);
        expectLog("s8 ", "a click on labels on top of each other");

        spots->onClick = [&](uint64_t) { spots.reset(); };
        expect(frame(600, 55, true, false), "a click that destroys its layer is lost");
        expect(!spots && !display.tooltip(), "a tooltip of a destroyed layer");
        frame(600, 55, true, false);
        expectLog("b7 ", "a click after a layer was destroyed");
    }

    void preparation() {
        SpectrumLabels display;
        auto second = std::make_unique<SpectrumLabelLayer>(SpectrumLabelRank::Spots, display);
        SpectrumLabelLayer first(SpectrumLabelRank::Bookmarks, display);
        double low = 0;
        first.beforeLayout = [&](const gui::SpectrumView& view) { low = view.low; second.reset(); };
        second->beforeLayout = [&](const gui::SpectrumView&) { throw std::runtime_error("a destroyed layer was prepared"); };
        display.prepare({ 5000, 6000 });
        expect(low == 5000, "a layer was not prepared for the view");
    }

    // The real waterfall, without the history that needs OpenGL.
    void waterfall() {
        auto& io = ImGui::GetIO();
        style::baseFont = io.Fonts->Fonts[0]; // the backend loads it
        SpectrumLabels display;
        TuningModel tuning;
        const auto waterfall = std::make_unique<ImGui::WaterFall>(&tuning, &display);
        waterfall->hideWaterfall();
        waterfall->setRawFFTSize(1024);
        waterfall->setCenterFrequency(5500);
        waterfall->setBandwidth(1000);
        waterfall->setViewBandwidth(1000);
        auto& vfo = tuning.addVfo("VFO");
        vfo.setSnapInterval(1);
        waterfall->addVFO("VFO", vfo);
        tuning.selectVfo("VFO");

        int clicks = 0;
        bool locked = false;
        SpectrumLabelLayer layer(SpectrumLabelRank::Spots, display);
        layer.setLabels({ { 1, 5600, "label", 0xFFFFFFFF } });
        layer.onClick = [&](uint64_t) {
            ++clicks;
            // As the receive path does it on its thread.
            auto pushed = std::async(std::launch::async, [&] {
                if (waterfall->getFFTBuffer()) { waterfall->pushFFT(); }
            });
            locked = pushed.wait_for(std::chrono::seconds(5)) != std::future_status::ready;
        };
        const auto frame = [&](ImVec2 mouse, bool down) {
            io.AddMousePosEvent(mouse.x, mouse.y);
            io.AddMouseButtonEvent(0, down);
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ImVec2(1000, 600));
            ImGui::Begin("Waterfall");
            waterfall->draw();
            ImGui::End();
            ImGui::EndFrame();
        };
        frame(ImVec2(5, 5), false);
        frame(ImVec2(5, 5), false);
        expect(display.placements().size() == 1, "the waterfall did not place the label");
        const auto place = display.placements()[0];
        const ImVec2 onLabel(place.line, (place.top + place.bottom) / 2);
        const float width = waterfall->fftAreaMax.x - waterfall->fftAreaMin.x;
        expect(std::abs(place.line - (waterfall->fftAreaMin.x + 0.6f * width)) <= 1, "the label is not at its frequency");

        frame(onLabel, false);
        frame(onLabel, true);
        frame(onLabel, false);
        expect(clicks == 1, "a click did not reach the label once");
        expect(!locked, "the receive path waits for the action of a click");
        expect(vfo.offset() == 0, "the click on a label also tuned the spectrum");

        // Beside the label the spectrum has the mouse, and the band plan its place.
        const ImVec2 beside(onLabel.x + 100, onLabel.y);
        frame(beside, false);
        frame(beside, true);
        frame(beside, false);
        expect(clicks == 1 && vfo.offset() > 100, "a click beside the label did not tune the spectrum");

        // Drag the frequency scale, release over the label, then tap beside it.
        const ImVec2 scale(beside.x, (waterfall->fftAreaMax.y + ImGui::GetTextLineHeight()));
        frame(scale, false);
        frame(scale, true);
        frame(ImVec2(scale.x + 40, scale.y), true);
        frame(ImVec2(scale.x + 40, scale.y), true);
        const double dragged = tuning.centerFrequency() + waterfall->getViewOffset();
        expect(dragged != 5500, "the frequency scale was not dragged");
        const auto moved = display.placements().at(0);
        const ImVec2 onMoved(moved.line, (moved.top + moved.bottom) / 2);
        frame(onMoved, true);
        frame(ImVec2(display.placements().at(0).line, onMoved.y), false);
        frame(ImVec2(display.placements().at(0).line, onMoved.y), false);
        const double released = tuning.centerFrequency() + waterfall->getViewOffset();
        const double tuned = vfo.offset();
        frame(ImVec2(beside.x + 150, beside.y), true);
        frame(ImVec2(beside.x + 150, beside.y), false);
        expect(tuning.centerFrequency() + waterfall->getViewOffset() == released, "a click went on with a finished drag");
        expect(vfo.offset() != tuned && clicks == 1, "a click after a drag did not tune");

        // Release outside of the waterfall, then press the spectrum at once.
        layer.setLabels({});
        frame(scale, false);
        frame(scale, true);
        frame(ImVec2(scale.x + 40, scale.y), true);
        frame(ImVec2(scale.x + 40, scale.y), true);
        frame(ImVec2(1500, 900), true);
        frame(ImVec2(1500, 900), false);
        const double view = tuning.centerFrequency() + waterfall->getViewOffset();
        const double offset = vfo.offset();
        const ImVec2 elsewhere(beside.x - 200, beside.y);
        frame(elsewhere, true);
        frame(elsewhere, true);
        frame(elsewhere, false);
        expect(tuning.centerFrequency() + waterfall->getViewOffset() == view, "a press went on with a drag released elsewhere");
        expect(vfo.offset() != offset, "a press after a release elsewhere did not tune");
        layer.setLabels({ { 1, 5600, "label", 0xFFFFFFFF } });

        bandplan::BandPlan_t plan;
        waterfall->bandplan = &plan;
        waterfall->setBandPlanPos(ImGui::WaterFall::BANDPLAN_POS_TOP);
        waterfall->showBandplan();
        frame(ImVec2(5, 5), false);
        expect(display.placements().at(0).top >= place.top + 2 * ImGui::GetTextLineHeight(), "the band plan covers the label");
        waterfall->removeVFO("VFO");
    }
}

int main() {
    return test_support::run("spectrum_labels_tests", [] {
        core::args.define('s', "server", "", false);
        frameless_ui::Context context;
        sharedRows();
        fullRows();
        lowArea();
        horizontal();
        clicks();
        preparation();
        waterfall();
    });
}
