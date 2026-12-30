// An open dialog keeps clicks and keys from the spectrum behind it.
#include "test_support.h"
#include "frameless_ui.h"

#include <core.h>
#include <gui/smgui.h>
#include <gui/widgets/popup_dialog.h>

namespace {
    using test_support::expect;

    // Draws one frame; whether the spectrum takes no input after it.
    template <class Draw>
    bool locks(Draw&& draw) {
        gui::mainWindow.lockWaterfallControls = false; // as MainWindow::draw() does
        frameless_ui::frame(draw);
        return gui::mainWindow.lockWaterfallControls;
    }

    void dialog() {
        PopupDialog dialog;
        bool close = false;
        const auto draw = [&] {
            if (dialog.begin("Dialog##test")) {
                if (close) { dialog.close(); }
                dialog.end();
            }
        };
        expect(!locks(draw), "a dialog that was not requested locks the spectrum");
        dialog.request();
        expect(locks(draw) && locks(draw) && dialog.isOpen(), "an open dialog does not lock the spectrum");
        close = true;
        locks(draw);
        expect(!dialog.isOpen() && !locks(draw), "a closed dialog locks the spectrum");

        // Closed by ImGui, as by a click outside.
        close = false;
        dialog.request();
        expect(locks(draw), "a dialog that was opened again does not lock the spectrum");
        expect(!locks([&] { ImGui::ClosePopupsOverWindow(nullptr, false); draw(); }) && !dialog.isOpen(),
               "a dialog that ImGui closed locks the spectrum");
    }

    void smGuiPopup() {
        bool open = false;
        const auto draw = [&] {
            if (open) { SmGui::OpenPopup("Popup##test"); }
            if (SmGui::BeginPopup("Popup##test", ImGuiWindowFlags_NoResize)) {
                if (!open) { ImGui::CloseCurrentPopup(); }
                SmGui::EndPopup();
            }
        };
        expect(!locks(draw), "a popup that is not open locks the spectrum");
        open = true;
        expect(locks(draw) && locks(draw), "an open popup does not lock the spectrum");
        open = false;
        locks(draw);
        expect(!locks(draw), "a closed popup locks the spectrum");
    }
}

int main() {
    return test_support::run("popup_dialog_tests", [] {
        core::args.define('s', "server", "", false);
        frameless_ui::Context context;
        dialog();
        smGuiPopup();
    });
}
