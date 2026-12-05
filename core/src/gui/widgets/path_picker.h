#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gui {
    class PathPicker {
    public:
        PathPicker(const PathPicker&) = delete;
        PathPicker& operator=(const PathPicker&) = delete;

        bool render(std::string id);
        // UI thread. Also allows completion when the widget is hidden.
        void poll();
        void setPath(std::string path, bool markChanged = false);
        void setPathAsync(std::string path);
        bool pathIsValid() const { return m_pathValid; }
        bool isValidatingPath() const { return bool(m_validation); }
        // Advances on edits and accepted dialog selections, including reselection.
        uint64_t pathRevision() const { return m_pathRevision; }
        std::string expandString(std::string input) const;

        std::string path;

    protected:
        enum class Kind { File, Folder };
        PathPicker(Kind kind, std::string defaultPath, std::vector<std::string> filters = {});
        ~PathPicker() = default;

    private:
        struct Request;
        struct Result {
            std::string path;
            bool valid;
        };
        using Cancelled = std::function<bool()>;
        using Work = std::function<std::optional<Result>(const Cancelled&)>;

        friend struct PathPickerTest;

        void openDialog();
        void validateEdit();
        void validatePath();
        void submit(bool dialog, Work work);
        void applyResult(const std::shared_ptr<Request>& request);
        void updateText();

        const Kind m_kind;
        const std::string m_root;
        const std::vector<std::string> m_filters;
        std::array<char, 2048> m_text{};
        bool m_pathValid = false;
        bool m_pathChanged = false;
        uint64_t m_pathRevision = 0;
        std::shared_ptr<Request> m_dialog;
        std::shared_ptr<Request> m_validation;
        // Held only by the widget. The queued callback checks this on the UI
        // thread before accessing the widget.
        std::shared_ptr<const int> m_lifetime = std::make_shared<const int>(0);
    };
}
