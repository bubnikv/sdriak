#pragma once
// Web pages in the user's default browser, on every platform SDRIAK runs on.
// backend::openUrl() makes the platform call; this layer decides what may be
// opened and keeps the UI thread from ever waiting for a browser.

#include <string>

namespace weblink {

    // "http(s)://host[:port]/" from parts, or "" when a part is unsafe: a
    // scheme other than http/https, a host that is not a DNS name, an IPv4
    // address or a bracketed IPv6 address, or a port outside 1..65535. The
    // port is left out when it is the scheme's default.
    std::string pageUrl(const std::string& scheme, const std::string& host, int port);

    // True for an http/https URL with a host as above, an optional port and
    // an optional path of printable ASCII without spaces, quotes, backslashes
    // or angle brackets. Anything else (file:, a local path, a command line)
    // is refused, so data from a directory can never start a program.
    bool isSafeUrl(const std::string& url);

    enum class State { Idle, Opening, Opened, Failed };

    // Starts opening url on a worker thread and returns at once. False, with
    // nothing started, when the URL is not safe or an open is in progress.
    bool open(const std::string& url);
    State state();
    // The URL of the last open(), for the "Copy link" fallback.
    std::string lastUrl();

}
