#include "web_link.h"

#include <backend.h>
#include <utils/flog.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace weblink {

    namespace {
        constexpr size_t kMaxUrl = 2048;

        bool isAlnum(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
        bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

        // A DNS name or IPv4 address (labels of letters, digits and '-', not
        // starting or ending with '-'), or "[...]" with an IPv6 address.
        bool validHost(const std::string& host) {
            if (host.empty() || host.size() > 255) { return false; }
            if (host.front() == '[') {
                if (host.size() < 4 || host.back() != ']') { return false; }
                for (size_t i = 1; i + 1 < host.size(); i++) {
                    const char c = host[i];
                    if (!isHex(c) && c != ':' && c != '.') { return false; }
                }
                return true;
            }
            size_t labelStart = 0;
            for (size_t i = 0; i <= host.size(); i++) {
                if (i == host.size() || host[i] == '.') {
                    const size_t len = i - labelStart;
                    if (len == 0 || len > 63) { return false; }
                    if (host[labelStart] == '-' || host[i - 1] == '-') { return false; }
                    labelStart = i + 1;
                }
                else if (!isAlnum(host[i]) && host[i] != '-') {
                    return false;
                }
            }
            return true;
        }

        bool validPathChar(char c) {
            if (c <= 0x20 || c >= 0x7f) { return false; }
            return c != '"' && c != '\'' && c != '\\' && c != '`' && c != '<' && c != '>';
        }

        std::atomic<State> g_state{ State::Idle };
        std::mutex g_mtx;
        std::string g_lastUrl;
    }

    std::string pageUrl(const std::string& scheme, const std::string& host, int port) {
        if (scheme != "http" && scheme != "https") { return {}; }
        if (!validHost(host) || port < 1 || port > 65535) { return {}; }
        const int defaultPort = scheme == "https" ? 443 : 80;
        std::string url = scheme + "://" + host;
        if (port != defaultPort) { url += ":" + std::to_string(port); }
        return url + "/";
    }

    bool isSafeUrl(const std::string& url) {
        if (url.size() > kMaxUrl) { return false; }
        size_t pos;
        if (url.rfind("http://", 0) == 0) { pos = 7; }
        else if (url.rfind("https://", 0) == 0) { pos = 8; }
        else { return false; }
        const size_t slash = url.find('/', pos);
        const std::string authority = url.substr(pos, slash == std::string::npos ? std::string::npos : slash - pos);
        // The port follows the last ':' outside the IPv6 brackets.
        std::string host = authority;
        const size_t bracket = authority.rfind(']');
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos && (bracket == std::string::npos || colon > bracket)) {
            const std::string port = authority.substr(colon + 1);
            if (port.empty() || port.size() > 5) { return false; }
            for (char c : port) {
                if (c < '0' || c > '9') { return false; }
            }
            const int p = std::stoi(port);
            if (p < 1 || p > 65535) { return false; }
            host = authority.substr(0, colon);
        }
        if (!validHost(host)) { return false; }
        if (slash != std::string::npos) {
            for (size_t i = slash; i < url.size(); i++) {
                if (!validPathChar(url[i])) { return false; }
            }
        }
        return true;
    }

    bool open(const std::string& url) {
        if (!isSafeUrl(url)) {
            flog::warn("Not opening an unsafe URL in the browser");
            return false;
        }
        State expected = g_state.load();
        if (expected == State::Opening) { return false; }
        if (!g_state.compare_exchange_strong(expected, State::Opening)) { return false; }
        {
            std::lock_guard lck(g_mtx);
            g_lastUrl = url;
        }
        // Detached: the platform call can take seconds (Windows shell, a
        // browser that starts in the foreground) and must not hold the UI.
        std::thread([url] {
            const bool ok = backend::openUrl(url);
            if (!ok) { flog::warn("Could not open {} in a web browser", url); }
            g_state = ok ? State::Opened : State::Failed;
        }).detach();
        return true;
    }

    State state() { return g_state.load(); }

    std::string lastUrl() {
        std::lock_guard lck(g_mtx);
        return g_lastUrl;
    }

}
