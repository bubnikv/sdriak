// weblink: which URLs may be handed to the platform's browser. Offline; it
// never opens anything.
#include <utils/web_link.h>

#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

    void require(bool cond, const std::string& what) {
        if (!cond) { throw std::runtime_error(what); }
    }

    void pageUrls() {
        require(weblink::pageUrl("http", "kiwi.example.org", 8073) == "http://kiwi.example.org:8073/", "http with port");
        require(weblink::pageUrl("https", "sdr.example.org", 443) == "https://sdr.example.org/", "https default port left out");
        require(weblink::pageUrl("http", "10.0.0.5", 80) == "http://10.0.0.5/", "IPv4, default port");
        require(weblink::pageUrl("http", "[2001:db8::1]", 8073) == "http://[2001:db8::1]:8073/", "bracketed IPv6");
        require(weblink::pageUrl("tcp", "host", 5555).empty(), "not a web scheme");
        require(weblink::pageUrl("file", "host", 80).empty(), "file scheme");
        require(weblink::pageUrl("http", "", 80).empty(), "empty host");
        require(weblink::pageUrl("http", "a b", 80).empty(), "space in host");
        require(weblink::pageUrl("http", "-x.example", 80).empty(), "label starting with '-'");
        require(weblink::pageUrl("http", "x..example", 80).empty(), "empty label");
        require(weblink::pageUrl("http", "host\"&calc", 80).empty(), "shell characters in host");
        require(weblink::pageUrl("http", "host", 0).empty(), "port 0");
        require(weblink::pageUrl("http", "host", 70000).empty(), "port above 65535");
    }

    void safeUrls() {
        require(weblink::isSafeUrl("https://github.com/bubnikv/sdriak"), "plain https link");
        require(weblink::isSafeUrl("http://kiwi.example.org:8073/"), "http with port");
        require(weblink::isSafeUrl("http://[::1]:8073/?f=7074usb"), "IPv6 with query");
        require(weblink::isSafeUrl("https://example.org"), "no path");
        require(!weblink::isSafeUrl("file:///etc/passwd"), "file URL");
        require(!weblink::isSafeUrl("C:\\Windows\\System32\\calc.exe"), "Windows path");
        require(!weblink::isSafeUrl("calc.exe"), "bare program name");
        require(!weblink::isSafeUrl("javascript:alert(1)"), "javascript URL");
        require(!weblink::isSafeUrl("http://host/a b"), "space in path");
        require(!weblink::isSafeUrl("http://host/\"x"), "quote in path");
        require(!weblink::isSafeUrl("http://host/a\\b"), "backslash in path");
        require(!weblink::isSafeUrl("http://host:/"), "empty port");
        require(!weblink::isSafeUrl("http://host:99999/"), "port out of range");
        require(!weblink::isSafeUrl("http://user@host/"), "user info");
        require(!weblink::isSafeUrl("http:///path"), "no host");
        require(!weblink::isSafeUrl("http://" + std::string(3000, 'a')), "too long");
    }

    void refusedWithoutOpening() {
        require(!weblink::open("file:///etc/passwd"), "open refuses an unsafe URL");
        require(weblink::state() == weblink::State::Idle, "nothing started");
    }
}

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
        { "page urls", pageUrls },
        { "safe urls", safeUrls },
        { "refused without opening", refusedWithoutOpening },
    };
    int failed = 0;
    for (const auto& [name, fn] : tests) {
        try {
            fn();
            std::printf("PASS %s\n", name);
        }
        catch (const std::exception& e) {
            std::printf("FAIL %s: %s\n", name, e.what());
            failed++;
        }
    }
    return failed ? 1 : 0;
}
