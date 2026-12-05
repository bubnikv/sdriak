#include <gui/widgets/path_picker.h>

#include <core.h>
#include <gui/file_dialogs.h>
#include <gui/ui_dispatcher.h>
#include <imgui.h>
#include <utils/flog.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <regex>
#include <thread>
#include <utility>

namespace gui {
    namespace {
        // Native dialogs and path checks have separate workers so a modal
        // dialog does not hold up validation in another picker.
        class PickerWorker {
        public:
            PickerWorker() : m_thread(&PickerWorker::run, this) {}

            void submit(std::weak_ptr<const void> request, std::function<void()> work) {
                {
                    std::lock_guard lock(m_mutex);
                    m_jobs.erase(std::remove_if(m_jobs.begin(), m_jobs.end(), [](const Job& job) {
                        return job.request.expired();
                    }), m_jobs.end());
                    m_jobs.push_back({std::move(request), std::move(work)});
                }
                m_ready.notify_one();
            }

        private:
            struct Job {
                std::weak_ptr<const void> request;
                std::function<void()> work;
            };

            void run() {
                for (;;) {
                    Job job;
                    {
                        std::unique_lock lock(m_mutex);
                        m_ready.wait(lock, [this] { return !m_jobs.empty(); });
                        job = std::move(m_jobs.front());
                        m_jobs.pop_front();
                    }
                    if (job.request.expired()) { continue; }
                    try { job.work(); }
                    catch (const std::exception& e) { flog::warn("Path picker worker: {}", e.what()); }
                    catch (...) { flog::warn("Path picker worker failed"); }
                }
            }

            std::mutex m_mutex;
            std::condition_variable m_ready;
            std::deque<Job> m_jobs;
            std::thread m_thread;
        };

        PickerWorker& pickerWorker(bool dialog) {
            // As with the DNS resolver, a filesystem or native dialog call
            // may still be blocked at process exit. Its worker owns the call.
            if (dialog) {
                static auto* const worker = new PickerWorker;
                return *worker;
            }
            static auto* const worker = new PickerWorker;
            return *worker;
        }

        std::string expandPath(std::string path, const std::string& root) {
            path = std::regex_replace(path, std::regex("%ROOT%"), root);
            return std::regex_replace(path, std::regex("//"), "/");
        }

        bool checkPath(const std::string& path, const std::string& root, bool directory) {
            std::error_code error;
            const auto expanded = expandPath(path, root);
            return directory ? std::filesystem::is_directory(expanded, error)
                             : std::filesystem::is_regular_file(expanded, error);
        }

        template<class Dialog, class IsCancelled>
        bool waitForDialog(Dialog& dialog, const IsCancelled& cancelled) {
            while (!dialog.ready()) {
                if (cancelled()) {
                    dialog.kill();
                    return false;
                }
            }
            return !cancelled();
        }
    }

    struct PathPicker::Request {
        explicit Request(uint64_t generation) : generation(generation) {}

        const uint64_t generation;
        std::optional<Result> result;
        std::atomic<bool> ready{false};
    };

    PathPicker::PathPicker(Kind kind, std::string defaultPath, std::vector<std::string> filters)
        : m_kind(kind), m_root(core::args["root"].s()), m_filters(std::move(filters)) {
        setPath(std::move(defaultPath));
    }

    void PathPicker::poll() {
        // A completed result remains available when the dispatcher is full.
        if (m_validation) { applyResult(m_validation); }
        if (m_dialog) { applyResult(m_dialog); }
    }

    bool PathPicker::render(std::string id) {
        poll();
        const ImGuiStyle& style = ImGui::GetStyle();
        const float buttonWidth = ImGui::CalcTextSize("...").x + style.FramePadding.x * 2.0f;
        const bool wasValid = m_pathValid;
        if (!wasValid) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.0f, 0.0f, 1.0f)); }
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttonWidth - style.ItemSpacing.x);
        if (ImGui::InputText(id.c_str(), m_text.data(), m_text.size())) { validateEdit(); }
        if (!wasValid) { ImGui::PopStyleColor(); }

        ImGui::SameLine();
        if (ImGui::Button(("..." + id + "_winselect").c_str(), ImVec2(buttonWidth, 0)) && !m_dialog) {
            openDialog();
        }
        return std::exchange(m_pathChanged, false);
    }

    void PathPicker::setPath(std::string value, bool markChanged) {
        m_validation.reset();
        m_dialog.reset();
        path = std::move(value);
        ++m_pathRevision;
        m_pathValid = !path.empty() && checkPath(path, m_root, m_kind == Kind::Folder);
        m_pathChanged = markChanged;
        updateText();
    }

    void PathPicker::setPathAsync(std::string value) {
        m_dialog.reset();
        path = std::move(value);
        updateText();
        validatePath();
    }

    std::string PathPicker::expandString(std::string input) const {
        return expandPath(std::move(input), m_root);
    }

    void PathPicker::updateText() {
        const auto size = (std::min)(path.size(), m_text.size() - 1);
        std::copy_n(path.data(), size, m_text.data());
        m_text[size] = '\0';
    }

    void PathPicker::validateEdit() {
        m_dialog.reset();
        path = m_text.data();
        validatePath();
    }

    void PathPicker::validatePath() {
        ++m_pathRevision;
        m_validation.reset();
        m_pathValid = false;
        m_pathChanged = false;
        if (path.empty()) { return; }
        submit(false, [value = path, root = m_root, directory = m_kind == Kind::Folder](const Cancelled&) {
            return Result{value, checkPath(value, root, directory)};
        });
    }

    void PathPicker::openDialog() {
        submit(true, [start = m_pathValid ? path : std::string{}, root = m_root,
                      filters = m_filters, directory = m_kind == Kind::Folder](const Cancelled& cancelled)
                          -> std::optional<Result> {
            const auto parent = start.empty() ? std::string{} :
                std::filesystem::path(expandPath(start, root)).parent_path().string();
            std::string selected;
            if (directory) {
                pfd::select_folder dialog("Select Folder", parent);
                if (!waitForDialog(dialog, cancelled)) { return std::nullopt; }
                selected = dialog.result();
            }
            else {
                pfd::open_file dialog("Open File", parent, filters);
                if (!waitForDialog(dialog, cancelled)) { return std::nullopt; }
                auto files = dialog.result();
                if (!files.empty()) { selected = std::move(files.front()); }
            }
            if (selected.empty() || cancelled()) { return std::nullopt; }
            const bool valid = checkPath(selected, root, directory);
            return Result{std::move(selected), valid};
        });
    }

    void PathPicker::submit(bool dialog, Work work) {
        auto request = std::make_shared<Request>(uiDispatcher().generation());
        auto& current = dialog ? m_dialog : m_validation;
        current = request;
        std::weak_ptr<Request> pending = request;
        auto completion = [this, owner = std::weak_ptr<const int>(m_lifetime), pending] {
            if (owner.expired()) { return; }
            if (auto ready = pending.lock()) { applyResult(ready); }
        };

        try {
            pickerWorker(dialog).submit(pending, [pending, generation = request->generation,
                                                  work = std::move(work), completion = std::move(completion)]() mutable {
                const auto cancelled = [&] { return pending.expired() || uiDispatcher().generation() != generation; };
                if (cancelled()) { return; }

                std::optional<Result> result;
                try { result = work(cancelled); }
                catch (const std::exception& e) { flog::warn("Path picker: {}", e.what()); }
                catch (...) { flog::warn("Path picker failed"); }

                auto ready = pending.lock();
                if (!ready || cancelled()) { return; }
                ready->result = std::move(result);
                ready->ready.store(true, std::memory_order_release);
                (void)uiDispatcher().post(std::move(completion), generation);
            });
        }
        catch (const std::exception& e) {
            current.reset();
            flog::warn("Could not start path picker: {}", e.what());
        }
    }

    void PathPicker::applyResult(const std::shared_ptr<Request>& request) {
        const bool dialog = request == m_dialog;
        if (!dialog && request != m_validation) { return; }
        auto& current = dialog ? m_dialog : m_validation;
        if (request->generation != uiDispatcher().generation()) {
            current.reset();
            return;
        }
        if (!request->ready.load(std::memory_order_acquire)) { return; }

        auto completed = std::move(current);
        if (!completed->result) { return; }
        if (dialog) {
            m_validation.reset();
            path = std::move(completed->result->path);
            ++m_pathRevision;
            updateText();
        }
        m_pathValid = completed->result->valid;
        m_pathChanged = dialog || m_pathValid;
    }
}
