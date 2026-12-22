// backend::openUrl() for the desktop backend: Windows, macOS, Linux and the
// other Unix-likes. The caller (weblink::open) has validated the URL and runs
// this on a worker thread, so blocking here never stalls the UI.
#include <backend.h>
#include <utils/flog.h>

#ifdef _WIN32
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#else
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
extern char** environ;
#endif

namespace backend {

#ifdef _WIN32

    bool openUrl(const std::string& url) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, nullptr, 0);
        if (n <= 0) { return false; }
        std::wstring wide((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wide.data(), n);
        // ShellExecuteEx may hand the URL to a COM-based handler; Microsoft
        // asks for an apartment-threaded COM thread without OLE1 DDE.
        const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        SHELLEXECUTEINFOW info{};
        info.cbSize = sizeof(info);
        info.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        info.lpVerb = L"open";
        info.lpFile = wide.c_str();
        info.nShow = SW_SHOWNORMAL;
        const bool ok = ShellExecuteExW(&info) != FALSE;
        if (!ok) { flog::warn("ShellExecuteEx failed with error {}", (int)GetLastError()); }
        if (SUCCEEDED(co)) { CoUninitialize(); }
        return ok;
    }

#else

    namespace {
        // The environment for the program we start. Inside an AppImage the
        // launcher (AppRun) put the bundled libraries and programs first in
        // LD_LIBRARY_PATH and PATH; a browser inheriting them can load our
        // libraries and crash. AppRun keeps the originals in SDRIAK_ORIG_*;
        // without them, drop every entry under $APPDIR.
        std::vector<std::string> childEnvironment() {
            std::vector<std::string> env;
            for (char** e = environ; e && *e; e++) { env.emplace_back(*e); }
            const char* appdir = getenv("APPDIR");
            if (!appdir || !*appdir || !getenv("APPIMAGE")) { return env; }

            auto restored = [&](const char* name) -> std::optional<std::string> {
                const std::string saved = std::string("SDRIAK_ORIG_") + name;
                if (const char* orig = getenv(saved.c_str())) { return std::string(orig); }
                const char* cur = getenv(name);
                if (!cur) { return std::nullopt; }
                std::string out, part;
                const std::string value = cur, prefix = appdir;
                size_t start = 0;
                while (start <= value.size()) {
                    const size_t end = value.find(':', start);
                    part = value.substr(start, end == std::string::npos ? std::string::npos : end - start);
                    if (!part.empty() && part.rfind(prefix, 0) != 0) { out += (out.empty() ? "" : ":") + part; }
                    if (end == std::string::npos) { break; }
                    start = end + 1;
                }
                return out;
            };
            const auto ldPath = restored("LD_LIBRARY_PATH");
            const auto path = restored("PATH");
            std::vector<std::string> out;
            for (const auto& kv : env) {
                if (kv.rfind("LD_LIBRARY_PATH=", 0) == 0 || kv.rfind("PATH=", 0) == 0 || kv.rfind("SDRIAK_ORIG_", 0) == 0) { continue; }
                out.push_back(kv);
            }
            if (ldPath && !ldPath->empty()) { out.push_back("LD_LIBRARY_PATH=" + *ldPath); }
            if (path) { out.push_back("PATH=" + *path); }
            return out;
        }

        // Starts argv[0] (looked up in PATH) in its own session, with output
        // and input on /dev/null and default signal handling. -1 on failure.
        pid_t spawn(const std::vector<std::string>& argv, const std::vector<std::string>& env) {
            std::vector<char*> args, envp;
            for (const auto& a : argv) { args.push_back(const_cast<char*>(a.c_str())); }
            args.push_back(nullptr);
            for (const auto& e : env) { envp.push_back(const_cast<char*>(e.c_str())); }
            envp.push_back(nullptr);

            posix_spawn_file_actions_t actions;
            posix_spawnattr_t attr;
            posix_spawn_file_actions_init(&actions);
            posix_spawnattr_init(&attr);
            posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
            posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
            posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
            short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#ifdef POSIX_SPAWN_SETSID
            flags |= POSIX_SPAWN_SETSID; // the browser outlives us and our terminal
#endif
            posix_spawnattr_setflags(&attr, flags);
            sigset_t none, defaults;
            sigemptyset(&none);
            posix_spawnattr_setsigmask(&attr, &none);
            sigemptyset(&defaults);
            for (int s : { SIGPIPE, SIGINT, SIGTERM, SIGHUP, SIGCHLD }) { sigaddset(&defaults, s); }
            posix_spawnattr_setsigdefault(&attr, &defaults);

            pid_t pid = -1;
            const int err = posix_spawnp(&pid, args[0], &actions, &attr, args.data(), envp.data());
            posix_spawn_file_actions_destroy(&actions);
            posix_spawnattr_destroy(&attr);
            return err == 0 ? pid : -1;
        }

        enum class Outcome { Succeeded, Failed, StillRunning };

        // xdg-open usually exits at once; some desktops let it run the browser
        // in the foreground. Wait a few seconds, then leave a thread to reap.
        Outcome waitBriefly(pid_t pid) {
            using namespace std::chrono;
            const auto until = steady_clock::now() + seconds(5);
            while (steady_clock::now() < until) {
                int status = 0;
                const pid_t r = waitpid(pid, &status, WNOHANG);
                if (r == pid) { return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? Outcome::Succeeded : Outcome::Failed; }
                if (r < 0) { return Outcome::Succeeded; } // SIGCHLD ignored: no status to read
                std::this_thread::sleep_for(milliseconds(50));
            }
            std::thread([pid] {
                int status = 0;
                waitpid(pid, &status, 0);
            }).detach();
            return Outcome::StillRunning;
        }
    }

    bool openUrl(const std::string& url) {
        std::vector<std::vector<std::string>> candidates;
#ifdef __APPLE__
        candidates.push_back({ "/usr/bin/open", url });
#else
        candidates.push_back({ "xdg-open", url });
        candidates.push_back({ "gio", "open", url });
        if (const char* browser = getenv("BROWSER"); browser && *browser) {
            // $BROWSER may list several programs, separated by ':'.
            std::string list = browser;
            size_t start = 0;
            while (start < list.size()) {
                const size_t end = list.find(':', start);
                std::string prog = list.substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (!prog.empty() && prog.find_first_of(" \t%") == std::string::npos) { candidates.push_back({ prog, url }); }
                if (end == std::string::npos) { break; }
                start = end + 1;
            }
        }
        candidates.push_back({ "sensible-browser", url });
        candidates.push_back({ "x-www-browser", url });
#endif
        const auto env = childEnvironment();
        for (const auto& argv : candidates) {
            const pid_t pid = spawn(argv, env);
            if (pid < 0) { continue; }
            const Outcome outcome = waitBriefly(pid);
            if (outcome != Outcome::Failed) { return true; }
            flog::warn("{} could not open the URL", argv[0]);
        }
        return false;
    }

#endif

}
