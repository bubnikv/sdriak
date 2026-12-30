#pragma once
// Presses widgets of a module without a window or a renderer, then lets the
// app loop run without drawing a frame.
#include "test_support.h"

#include <gui/gui.h>
#include <gui/tuning_display.h>
#include <gui/ui_dispatcher.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <signal_path/signal_path.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

namespace frameless_ui {
    class Context {
    public:
        Context() {
            gui::connectTuningDisplay();
            ImGui::CreateContext();
            auto& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.DisplaySize = ImVec2(1280, 720);
            unsigned char* pixels;
            int width, height;
            io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
        }
        ~Context() { ImGui::DestroyContext(); }
        Context(const Context&) = delete;
        Context& operator=(const Context&) = delete;
    };

    template <class Draw>
    void frame(Draw&& draw) {
        ImGui::NewFrame();
        ImGui::Begin("Test");
        draw();
        ImGui::End();
        ImGui::EndFrame();
    }

    // Presses the button with this label in the named window. Takes two frames.
    template <class Draw>
    void press(const char* window, const char* label, Draw&& draw) {
        frame(draw);
        const auto* target = ImGui::FindWindowByName(window);
        test_support::expect(target != nullptr, "the module did not draw its window");
        ImGui::ActivateItemByID(ImHashStr(label, 0, target->ID));
        frame(draw);
    }

    // Sends the main waterfall an empty spectrum at the default rate, as the
    // receive path does with or without frames.
    class EmptySpectrum {
    public:
        EmptySpectrum() : m_thread([this] {
            while (!m_stop) {
                if (float* line = gui::waterfall.getFFTBuffer()) {
                    std::fill_n(line, gui::waterfall.getRawFFTSize(), -140.0f);
                    gui::waterfall.pushFFT();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }) {}
        ~EmptySpectrum() { m_stop = true; m_thread.join(); }

    private:
        std::atomic<bool> m_stop{false};
        std::thread m_thread;
    };

    // Shows this span and selects the VFO for the user.
    inline void showSpan(double centre, double width, const std::string& vfo) {
        gui::waterfall.setRawFFTSize(1024);
        gui::waterfall.setBandwidth(width);
        gui::waterfall.setViewBandwidth(width);
        gui::waterfall.setCenterFrequency(centre);
        sigpath::tuningModel.selectVfo(vfo);
    }

    // Passes of the app loop without a frame, until the predicate holds.
    template <class Predicate>
    bool passesUntil(Predicate ready, std::chrono::milliseconds limit) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!ready() && std::chrono::steady_clock::now() < deadline) {
            gui::uiDispatcher().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return ready();
    }
}
