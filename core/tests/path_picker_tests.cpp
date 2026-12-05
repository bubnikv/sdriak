#include "test_support.h"

#include <core.h>
#include <gui/ui_dispatcher.h>
#include <gui/widgets/file_select.h>
#include <gui/widgets/folder_select.h>

#include <atomic>
#include <memory>
#include <thread>
#include <utility>

namespace gui {
    struct PathPickerTest {
        struct DialogRun {
            std::atomic<bool> started{false};
            std::atomic<bool> cancelled{false};
        };

        static void edit(PathPicker& picker, const std::string& path) {
            picker.path = path;
            picker.updateText();
            picker.validateEdit();
        }

        static void completeDialogWith(PathPicker& picker, std::optional<std::string> path) {
            picker.submit(true, [path = std::move(path)](const PathPicker::Cancelled&) -> std::optional<PathPicker::Result> {
                if (!path) { return std::nullopt; }
                return PathPicker::Result{*path, true};
            });
        }

        static bool dialogPending(const PathPicker& picker) { return bool(picker.m_dialog); }
        static bool takeChange(PathPicker& picker) { return std::exchange(picker.m_pathChanged, false); }

        static void waitForOwnerRetirement(PathPicker& picker, std::shared_ptr<DialogRun> run) {
            picker.submit(true, [run = std::move(run)](const PathPicker::Cancelled& cancelled) -> std::optional<PathPicker::Result> {
                run->started = true;
                const auto deadline = UiDispatcher::Clock::now() + std::chrono::seconds(5);
                while (!cancelled() && UiDispatcher::Clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                run->cancelled = cancelled();
                return std::nullopt;
            });
        }

        static void pollDialog(PathPicker& picker) {
            if (picker.m_dialog) { picker.applyResult(picker.m_dialog); }
        }
    };
}

namespace {
    using namespace std::chrono_literals;
    using test_support::expect;
    using gui::PathPickerTest;

    template<class Predicate>
    void waitUntil(Predicate ready) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!ready()) {
            expect(std::chrono::steady_clock::now() < deadline, "path work did not finish");
            std::this_thread::sleep_for(1ms);
        }
    }

    template<class Predicate>
    void pumpUntil(Predicate ready) {
        waitUntil([&] {
            gui::uiDispatcher().drain();
            return ready();
        });
    }

    void checkPickerResults() {
        test_support::TemporaryDirectory temp("path-picker-");
        const auto filePath = (temp.path / "recording.wav").string();
        test_support::writeFile(temp.path / "recording.wav", "test");
        FileSelect file("");
        PathPickerTest::edit(file, filePath);
        pumpUntil([&] { return file.pathIsValid(); });
        expect(PathPickerTest::takeChange(file) && !PathPickerTest::takeChange(file), "edit did not notify once");

        FolderSelect folder("");
        PathPickerTest::edit(folder, temp.path.string());
        pumpUntil([&] { return folder.pathIsValid(); });
        expect(PathPickerTest::takeChange(folder), "valid folder did not report a change");

        PathPickerTest::completeDialogWith(folder, std::nullopt);
        const auto folderRevision = folder.pathRevision();
        pumpUntil([&] { return !PathPickerTest::dialogPending(folder); });
        expect(folder.pathIsValid() && !PathPickerTest::takeChange(folder) &&
               folder.pathRevision() == folderRevision, "cancel changed the folder");

        PathPickerTest::completeDialogWith(file, "old selection");
        file.setPath(filePath);
        gui::uiDispatcher().drain();
        expect(file.path == filePath && !PathPickerTest::takeChange(file), "old result replaced a newer path");

        PathPickerTest::completeDialogWith(file, "old selection");
        PathPickerTest::edit(file, filePath);
        pumpUntil([&] { return file.pathIsValid(); });
        expect(file.path == filePath && PathPickerTest::takeChange(file), "older dialog overrode text input");

        const auto fileRevision = file.pathRevision();
        file.setPathAsync(filePath);
        expect(file.pathRevision() != fileRevision && file.isValidatingPath() && !file.pathIsValid(),
               "restored path did not begin a new validation");
        waitUntil([&] {
            file.poll();
            return file.pathIsValid();
        });
        expect(PathPickerTest::takeChange(file), "hidden picker lost restored path completion");
    }

    void checkRetiredOwnerAndFullQueue() {
        auto& dispatcher = gui::uiDispatcher();
        dispatcher.close();
        dispatcher.open();
        auto file = std::make_unique<FileSelect>("");
        auto run = std::make_shared<PathPickerTest::DialogRun>();
        PathPickerTest::waitForOwnerRetirement(*file, run);
        waitUntil([&] { return run->started.load(); });
        file.reset();
        waitUntil([&] { return run->cancelled.load(); });

        file = std::make_unique<FileSelect>("");
        PathPickerTest::completeDialogWith(*file, "retired selection");
        waitUntil([&] {
            auto stats = dispatcher.diagnostics();
            return stats && stats->pending > 0;
        });
        file.reset();
        dispatcher.drain(256, 1s);

        FolderSelect folder("");
        for (std::size_t i = 0; i < gui::UiDispatcher::kMaxPendingTasks; ++i) {
            expect(dispatcher.post([] {}), "queue filled before test capacity");
        }
        auto initial = dispatcher.diagnostics().value().rejected;
        PathPickerTest::completeDialogWith(folder, "selected folder");
        waitUntil([&] {
            auto stats = dispatcher.diagnostics();
            return stats && stats->rejected > initial;
        });
        PathPickerTest::pollDialog(folder);
        expect(folder.path == "selected folder" && PathPickerTest::takeChange(folder), "full queue lost a result");
        expect(!PathPickerTest::dialogPending(folder), "full queue left the picker busy");
    }

    void checkStaleSessionResult() {
        auto& dispatcher = gui::uiDispatcher();
        dispatcher.close();
        dispatcher.open();
        FolderSelect folder("");
        PathPickerTest::completeDialogWith(folder, "earlier session");
        waitUntil([&] {
            auto stats = dispatcher.diagnostics();
            return stats && stats->pending > 0;
        });
        dispatcher.close();
        dispatcher.open();
        PathPickerTest::pollDialog(folder);
        expect(folder.path.empty() && !PathPickerTest::takeChange(folder), "old UI session applied a result");
        expect(!PathPickerTest::dialogPending(folder), "stale UI session left the picker busy");
    }
}

int main() {
    return test_support::run("path_picker_tests", [] {
        core::args.define('r', "root", "Test root", std::string("."));
        auto& dispatcher = gui::uiDispatcher();
        dispatcher.open();
        checkPickerResults();
        checkRetiredOwnerAndFullQueue();
        checkStaleSessionResult();
        dispatcher.close();
    });
}
