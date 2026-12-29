// net::websock::WSClient against an in-process WebSocket server on loopback:
// echo of text, binary and a 300 kB message; a fragmented message with a PING
// between fragments (libcurl must answer it) and the close handshake;
// redirects (absolute and relative, path case kept, a redirect to the site
// root keeps the endpoint, the redirect cap); a
// refused upgrade and a refused connect; stop during the handshake; ten
// stop/start cycles on one client; sends from a second thread while frames
// stream in; a peer that drops TCP without a close frame.
// KiwiSDRClient: SND packet parsing and refusal wording, then a fake Kiwi on
// loopback (/VER, the krec path, the setup order, the server's 20250 rate in
// SET AR OK and the passband, flagged and little-endian packets, a seq gap,
// ADC overload) and a fake Kiwi that answers too_busy.
//
// `websock_tests --live <url> [--kiwi]` instead opens one real connection
// (for wss:// checks); "{ts}" in the url is replaced by the time in ms.
// `websock_tests --kiwi-client host:port` runs KiwiSDRClient's whole connect
// path once: the /VER scheme probe, then the websocket, until IQ arrives;
// with --via-test-proxy after it, through the in-process authenticating proxy.
// `websock_tests --kiwi-waterfall host:port [kHz [plain]]` runs one session with the
// server waterfall: W/F first, then SND; zoom 0, then zoom 8 around the
// tuned frequency (default 10 000 kHz); prints the setup and each zoom's
// frames. `plain` asks for uncompressed frames (wf_comp=0).
// `websock_tests --kiwi-narrow host:port carrier_kHz` compares IQ and narrow
// mode on one steady carrier (levels must agree).
#include <utils/base64.h>
#include <utils/networking.h>
#include <utils/proto/picohash.h>
#include <utils/proto/kiwisdr.h>
#include <utils/proto/kiwisdr_wf.h>
#include <utils/proto/websock.h>
#include <utils/proxy.h>

#include "test_http_proxy.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
    using Clock = std::chrono::steady_clock;
    using net::websock::WSClient;

    void require(bool condition, const std::string& message) {
        if (!condition) { throw std::runtime_error(message); }
    }

    [[noreturn]] void hang(const char* what) {
        std::fprintf(stderr, "FAIL (hang): %s\n", what);
        std::fflush(stderr);
        std::_Exit(2);
    }

    long long msSince(Clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count();
    }

    // Ports below the Linux (32768+) and Windows (49152+) ephemeral ranges;
    // a different block from networking_tests so the two can run in parallel.
    // Each test group has its own 20 ports, as ctest runs the groups in parallel.
    uint16_t firstTestPort = 24460;

    net::Listener listenOnTestPort(uint16_t& port) {
        for (port = firstTestPort; port < firstTestPort + 20; port++) {
            try { return net::listen("127.0.0.1", port); }
            catch (const std::exception&) {}
        }
        throw std::runtime_error("could not reserve a loopback test port");
    }

    // ---- minimal RFC 6455 server side ----

    struct Peer {
        net::Conn conn;
        std::string buf;

        bool fill() {
            uint8_t tmp[16384];
            const int n = conn->read(sizeof(tmp), tmp, false);
            if (n <= 0) { return false; }
            buf.append(reinterpret_cast<const char*>(tmp), (size_t)n);
            return true;
        }
        bool need(size_t n) {
            while (buf.size() < n) {
                if (!fill()) { return false; }
            }
            return true;
        }
        std::string take(size_t n) {
            std::string out = buf.substr(0, n);
            buf.erase(0, n);
            return out;
        }
        void send(const std::string& s) {
            conn->write((int)s.size(), reinterpret_cast<uint8_t*>(const_cast<char*>(s.data())));
        }
        // Blocks until the client closes the connection.
        void drainUntilClosed() {
            while (fill()) { buf.clear(); }
        }
    };

    struct Request {
        bool ok = false;
        std::string path;
        std::string key;
    };

    Request readRequest(Peer& p) {
        size_t end;
        while ((end = p.buf.find("\r\n\r\n")) == std::string::npos) {
            if (!p.fill()) { return {}; }
        }
        const std::string head = p.take(end + 4);
        Request r;
        const size_t sp1 = head.find(' ');
        const size_t sp2 = head.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) { return {}; }
        r.path = head.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string lower = head;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char ch) { return (char)std::tolower(ch); });
        const std::string name = "sec-websocket-key:";
        const size_t k = lower.find(name);
        if (k != std::string::npos) {
            const size_t e = head.find("\r\n", k);
            std::string v = head.substr(k + name.size(), e - k - name.size());
            v.erase(0, v.find_first_not_of(' '));
            v.erase(v.find_last_not_of(' ') + 1);
            r.key = v;
        }
        r.ok = true;
        return r;
    }

    void accept101(Peer& p, const Request& r) {
        const std::string in = r.key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        _picohash_sha1_ctx_t ctx;
        _picohash_sha1_init(&ctx);
        _picohash_sha1_update(&ctx, in.data(), in.size());
        uint8_t digest[PICOHASH_SHA1_DIGEST_LENGTH];
        _picohash_sha1_final(&ctx, digest);
        p.send("HTTP/1.1 101 Switching Protocols\r\n"
               "Upgrade: websocket\r\n"
               "Connection: Upgrade\r\n"
               "Sec-WebSocket-Accept: " + base64::encode(digest, sizeof(digest)) + "\r\n\r\n");
    }

    void respond(Peer& p, const std::string& statusLine, const std::string& extraHeaders = "") {
        p.send("HTTP/1.1 " + statusLine + "\r\n" + extraHeaders +
               "Content-Length: 0\r\nConnection: close\r\n\r\n");
    }

    // Server-to-client frame (unmasked).
    std::string frame(int opcode, const std::string& payload, bool fin = true) {
        std::string out;
        out.push_back((char)((fin ? 0x80 : 0x00) | (opcode & 0x0f)));
        const size_t n = payload.size();
        if (n <= 125) {
            out.push_back((char)n);
        }
        else if (n <= 0xffff) {
            out.push_back((char)126);
            out.push_back((char)(n >> 8));
            out.push_back((char)(n & 0xff));
        }
        else {
            out.push_back((char)127);
            for (int i = 7; i >= 0; i--) { out.push_back((char)((uint64_t)n >> (8 * i))); }
        }
        return out + payload;
    }

    struct Frame {
        int opcode = -1; // -1: connection closed
        bool fin = false;
        bool masked = false;
        std::string payload;
    };

    Frame readFrame(Peer& p) {
        if (!p.need(2)) { return {}; }
        const uint8_t b0 = (uint8_t)p.buf[0];
        const uint8_t b1 = (uint8_t)p.buf[1];
        uint64_t len = b1 & 0x7f;
        size_t pos = 2;
        if (len == 126) {
            if (!p.need(4)) { return {}; }
            len = ((uint64_t)(uint8_t)p.buf[2] << 8) | (uint8_t)p.buf[3];
            pos = 4;
        }
        else if (len == 127) {
            if (!p.need(10)) { return {}; }
            len = 0;
            for (int i = 0; i < 8; i++) { len = (len << 8) | (uint8_t)p.buf[2 + i]; }
            pos = 10;
        }
        const bool masked = (b1 & 0x80) != 0;
        if (!p.need(pos + (masked ? 4 : 0) + (size_t)len)) { return {}; }
        p.take(pos);
        const std::string mask = masked ? p.take(4) : std::string();
        Frame f;
        f.opcode = b0 & 0x0f;
        f.fin = (b0 & 0x80) != 0;
        f.masked = masked;
        f.payload = p.take((size_t)len);
        if (masked) {
            for (size_t i = 0; i < f.payload.size(); i++) { f.payload[i] ^= mask[i % 4]; }
        }
        return f;
    }

    // Accepts connections one after another and hands each to the handler.
    class Server {
    public:
        using Handler = std::function<void(Peer&, const Request&, int index)>;

        explicit Server(Handler handler) : m_handler(std::move(handler)) {
            m_listener = listenOnTestPort(m_port);
            m_thread = std::thread([this] { run(); });
        }

        ~Server() {
            m_stop = true;
            // Wake a blocked accept() with a throwaway connection.
            try {
                auto wake = net::connect("127.0.0.1", m_port, 1000);
                if (wake) { wake->close(); }
            }
            catch (...) {}
            m_listener->close();
            m_thread.join();
        }

        std::string url(const std::string& path) const {
            return "ws://127.0.0.1:" + std::to_string(m_port) + path;
        }
        uint16_t port() const { return m_port; }

        std::vector<std::string> paths() const {
            std::lock_guard<std::mutex> lock(m_mtx);
            return m_paths;
        }

        // Waits until `count` connections have been fully handled.
        bool waitHandled(int count, int ms) {
            std::unique_lock<std::mutex> lock(m_mtx);
            return m_cv.wait_for(lock, std::chrono::milliseconds(ms), [&] { return m_handled >= count; });
        }

        int handled() const {
            std::lock_guard<std::mutex> lock(m_mtx);
            return m_handled;
        }

        // Set by handlers when a client frame was not masked (RFC 6455 §5.1).
        std::atomic<bool> unmaskedFrame{false};

    private:
        void run() {
            for (int index = 0;;) {
                net::Conn conn;
                try { conn = m_listener->accept(); }
                catch (...) { return; }
                if (m_stop || !conn) { return; }
                Peer peer{ std::move(conn) };
                const Request req = readRequest(peer);
                if (req.ok) {
                    {
                        std::lock_guard<std::mutex> lock(m_mtx);
                        m_paths.push_back(req.path);
                    }
                    try { m_handler(peer, req, index); }
                    catch (...) {}
                    index++;
                }
                // A handler may take the connection to serve it on a thread.
                if (peer.conn) { peer.conn->close(); }
                if (req.ok) {
                    std::lock_guard<std::mutex> lock(m_mtx);
                    m_handled++;
                    m_cv.notify_all();
                }
            }
        }

        Handler m_handler;
        net::Listener m_listener;
        uint16_t m_port = 0;
        std::thread m_thread;
        std::atomic<bool> m_stop{false};
        mutable std::mutex m_mtx;
        std::condition_variable m_cv;
        std::vector<std::string> m_paths;
        int m_handled = 0;
    };

    // Echoes data frames until the client closes; answers a close frame.
    Server::Handler echoHandler(Server*& self) {
        return [&self](Peer& p, const Request& r, int) {
            accept101(p, r);
            for (;;) {
                Frame f = readFrame(p);
                if (f.opcode < 0) { return; }
                if (!f.masked && self) { self->unmaskedFrame = true; }
                if (f.opcode == 8) {
                    p.send(frame(8, f.payload));
                    return;
                }
                if (f.opcode == 1 || f.opcode == 2) { p.send(frame(f.opcode, f.payload)); }
            }
        };
    }

    // ---- client side ----

    struct Message {
        bool binary;
        std::string data;
        bool operator==(const Message& o) const { return binary == o.binary && data == o.data; }
    };

    struct Collector {
        std::mutex mtx;
        std::condition_variable cv;
        std::vector<Message> msgs;
        std::atomic<int> connected{0};
        std::atomic<int> disconnected{0};

        void attach(WSClient& ws) {
            ws.onTextMessage = [this](const std::string& s) { push(false, s); };
            ws.onBinaryMessage = [this](const std::string& s) { push(true, s); };
            ws.onConnected = [this] { markConnected(); };
            ws.onDisconnected = [this] {
                std::lock_guard<std::mutex> lock(mtx);
                disconnected++;
                cv.notify_all();
            };
        }
        void markConnected() {
            std::lock_guard<std::mutex> lock(mtx);
            connected++;
            cv.notify_all();
        }
        void push(bool binary, const std::string& s) {
            std::lock_guard<std::mutex> lock(mtx);
            msgs.push_back({ binary, s });
            cv.notify_all();
        }
        size_t count() {
            std::lock_guard<std::mutex> lock(mtx);
            return msgs.size();
        }
        // pred runs under mtx.
        bool waitFor(const std::function<bool()>& pred, int ms) {
            std::unique_lock<std::mutex> lock(mtx);
            return cv.wait_for(lock, std::chrono::milliseconds(ms), pred);
        }
    };

    class ClientRun {
    public:
        ClientRun() = default;
        ClientRun(const ClientRun&) = delete;
        ClientRun& operator=(const ClientRun&) = delete;
        // A failed check can leave before join(); a joinable std::thread
        // would call std::terminate here.
        ~ClientRun() {
            if (m_thread.joinable()) {
                m_ws->stopSocket();
                join(5000, "client thread still running after a failed check");
            }
        }

        void start(WSClient& ws, const std::string& url) {
            m_ws = &ws;
            m_done = false;
            m_error = nullptr;
            m_thread = std::thread([this, &ws, url] {
                try { ws.connectAndReceiveLoop(url); }
                catch (...) { m_error = std::current_exception(); }
                m_done = true;
            });
        }
        // Joins, or ends the process if the loop does not return in time:
        // a hang is the failure the deadline exists to catch.
        void join(int ms, const char* what) {
            const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
            while (!m_done && Clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            if (!m_done) { hang(what); }
            m_thread.join();
        }
        bool done() const { return m_done; }
        bool failed() const { return m_error != nullptr; }
        std::string errorText() const {
            if (!m_error) { return {}; }
            try { std::rethrow_exception(m_error); }
            catch (const std::exception& e) { return e.what(); }
            catch (...) { return "unknown exception"; }
        }

    private:
        WSClient* m_ws = nullptr;
        std::thread m_thread;
        std::atomic<bool> m_done{false};
        std::exception_ptr m_error;
    };

    void requireNoError(const ClientRun& run, const std::string& test) {
        require(!run.failed(), test + ": unexpected exception: " + run.errorText());
    }

    // ---- tests ----

    void echoTextBinaryLarge() {
        Server* self = nullptr;
        Server srv(echoHandler(self));
        self = &srv;
        WSClient ws;
        Collector c;
        c.attach(ws);
        std::string big(300000, '\0');
        for (size_t i = 0; i < big.size(); i++) { big[i] = (char)(i * 7 + 3); }
        ws.onConnected = [&] {
            ws.sendString("hello");
            ws.sendBinary({ 0, 1, 2, 255 });
            ws.sendBinary(std::vector<uint8_t>(big.begin(), big.end()));
            c.markConnected();
        };
        ClientRun run;
        run.start(ws, srv.url("/echo"));
        require(c.waitFor([&] { return c.msgs.size() >= 3; }, 5000), "echo: not all messages came back");
        require(ws.effectiveUrl() == srv.url("/echo"), "echo: effectiveUrl is " + ws.effectiveUrl());
        ws.stopSocket();
        run.join(2000, "echo: loop did not stop");
        requireNoError(run, "echo");
        require(c.msgs[0] == Message{ false, "hello" }, "echo: text message differs");
        require(c.msgs[1] == Message{ true, std::string("\x00\x01\x02\xff", 4) }, "echo: binary message differs");
        require(c.msgs[2] == Message{ true, big }, "echo: 300 kB message differs");
        require(c.connected == 1 && c.disconnected == 1, "echo: connect/disconnect callbacks");
        require(ws.isStopped(), "echo: not stopped after the loop");
        srv.waitHandled(1, 2000);
        require(!srv.unmaskedFrame, "echo: client sent an unmasked frame");
    }

    void fragmentsPingAndClose() {
        std::mutex mtx;
        Frame pong, closeReply;
        Server srv([&](Peer& p, const Request& r, int) {
            accept101(p, r);
            p.send(frame(1, "frag-", false));
            p.send(frame(9, "pp"));            // control frame between fragments
            p.send(frame(0, "ment", false));
            p.send(frame(0, "ed", true));
            Frame f = readFrame(p);
            p.send(frame(2, std::string("\x10\x20", 2)));
            p.send(frame(8, std::string("\x03\xe8", 2) + "bye"));
            Frame g = readFrame(p);
            std::lock_guard<std::mutex> lock(mtx);
            pong = f;
            closeReply = g;
        });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/frag"));
        run.join(5000, "fragments: loop did not end on the server's close");
        requireNoError(run, "fragments");
        require(srv.waitHandled(1, 2000), "fragments: server handler did not finish");
        require(c.msgs.size() == 2, "fragments: expected 2 messages, got " + std::to_string(c.msgs.size()));
        require(c.msgs[0] == Message{ false, "frag-mented" }, "fragments: reassembled text is '" + c.msgs[0].data + "'");
        require(c.msgs[1] == Message{ true, std::string("\x10\x20", 2) }, "fragments: binary after fragments");
        std::lock_guard<std::mutex> lock(mtx);
        require(pong.opcode == 0xA && pong.payload == "pp", "fragments: no PONG with the PING payload");
        require(closeReply.opcode == 0x8, "fragments: no close reply");
        require(c.disconnected == 1 && ws.isStopped(), "fragments: disconnect state");
    }

    void redirectsKeepPathCase() {
        uint16_t port = 0;
        Server srv([&](Peer& p, const Request& r, int index) {
            if (r.path == "/Kiwi/1/SND" && index == 0) {
                // Same path, lower-cased, absolute, http scheme.
                respond(p, "302 Found", "Location: http://127.0.0.1:" + std::to_string(port) + "/kiwi/1/snd\r\n");
            }
            else if (r.path == "/Kiwi/1/SND") {
                respond(p, "301 Moved Permanently", "Location: /next\r\n"); // relative
            }
            else if (r.path == "/next") {
                accept101(p, r);
                p.send(frame(1, "landed"));
                p.drainUntilClosed();
            }
            else {
                respond(p, "404 Not Found");
            }
        });
        port = srv.port();
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/Kiwi/1/SND"));
        require(c.waitFor([&] { return !c.msgs.empty(); }, 5000), "redirect: no message after redirects");
        const std::string eff = ws.effectiveUrl();
        ws.stopSocket();
        run.join(2000, "redirect: loop did not stop");
        requireNoError(run, "redirect");
        const auto paths = srv.paths();
        require(paths.size() == 3 && paths[0] == "/Kiwi/1/SND" && paths[1] == "/Kiwi/1/SND" && paths[2] == "/next",
                "redirect: request paths not /Kiwi/1/SND, /Kiwi/1/SND, /next");
        require(eff == srv.url("/next"), "redirect: effectiveUrl is " + eff);
        require(c.msgs[0] == Message{ false, "landed" }, "redirect: message differs");
    }

    void redirectToRootKeepsEndpoint() {
        uint16_t port = 0;
        Server srv([&](Peer& p, const Request& r, int index) {
            if (index == 0) {
                // hra.remoteqth.com style: endpoint -> https site root.
                respond(p, "302 Found", "Location: http://127.0.0.1:" + std::to_string(port) + "/\r\n");
            }
            else if (r.path == "/kiwi/7/SND?x=1") {
                accept101(p, r);
                p.send(frame(1, "kept"));
                p.drainUntilClosed();
            }
            else {
                respond(p, "200 OK"); // the site root page
            }
        });
        port = srv.port();
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/kiwi/7/SND?x=1"));
        require(c.waitFor([&] { return !c.msgs.empty(); }, 5000), "root redirect: no message; error '" + run.errorText() + "'");
        ws.stopSocket();
        run.join(2000, "root redirect: loop did not stop");
        requireNoError(run, "root redirect");
        const auto paths = srv.paths();
        require(paths.size() == 2 && paths[1] == "/kiwi/7/SND?x=1", "root redirect: second request was not the endpoint");
        require(ws.effectiveUrl() == srv.url("/kiwi/7/SND?x=1"), "root redirect: effectiveUrl is " + ws.effectiveUrl());
    }

    void redirectCap() {
        Server srv([](Peer& p, const Request&, int) {
            respond(p, "302 Found", "Location: /loop\r\n");
        });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/start"));
        run.join(10000, "redirect cap: loop did not end");
        require(run.failed() && run.errorText().find("too many redirects") != std::string::npos,
                "redirect cap: expected 'too many redirects', got '" + run.errorText() + "'");
        srv.waitHandled(WSClient::kMaxRedirects + 1, 2000);
        require(srv.handled() == WSClient::kMaxRedirects + 1,
                "redirect cap: " + std::to_string(srv.handled()) + " requests");
        require(c.connected == 0 && c.disconnected == 0, "redirect cap: callbacks fired");
        require(ws.isStopped(), "redirect cap: not stopped");
    }

    void refusedUpgrade() {
        Server srv([](Peer& p, const Request&, int) { respond(p, "404 Not Found"); });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/nope"));
        run.join(5000, "refused upgrade: loop did not end");
        require(run.failed() && run.errorText().find("HTTP 404") != std::string::npos,
                "refused upgrade: expected 'HTTP 404', got '" + run.errorText() + "'");
        require(c.disconnected == 0 && ws.isStopped(), "refused upgrade: state");
    }

    void missingUpgradeResponseAndRedirectSecrets() {
        const std::string secret = "network-source-test-secret-41d1";
        Server srv([&](Peer& p, const Request&, int index) {
            if (index == 0) { respond(p, "302 Found", "Location: /closed?password=" + secret + "\r\n"); }
            // The redirect target accepts TCP and closes before HTTP.
        });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/start?password=" + secret));
        run.join(5000, "missing HTTP response: loop did not end");
        require(run.failed() && run.errorText().find("/closed") != std::string::npos,
                "missing HTTP response: expected the redirected endpoint");
        require(run.errorText().find(secret) == std::string::npos, "upgrade error exposes its query");
        require(c.connected == 0 && ws.effectiveUrl().empty(), "missing HTTP response was treated as a connection");
    }

    void queuedCommandsKeepOrder() {
        Server* self = nullptr;
        Server srv(echoHandler(self));
        self = &srv;
        WSClient ws;
        Collector c;
        c.attach(ws);
        // Queue before the worker runs so coalescing is deterministic.
        require(ws.queueString("superseded", "tune"), "enqueue tune");
        require(ws.queueString("latest tune", "tune"), "replace tune");
        require(ws.queueBatch({"setup start", "setup parameters"}), "enqueue setup together");
        require(ws.queueString("next tune", "tune"), "enqueue tune after setup");
        ClientRun run;
        run.start(ws, srv.url("/echo"));
        require(c.waitFor([&] { return c.msgs.size() >= 4; }, 3000), "queued commands were not delivered");
        ws.stopSocket();
        run.join(2000, "queued commands: loop did not stop");
        requireNoError(run, "queued commands");
        require(c.msgs == std::vector<Message>{{false, "latest tune"}, {false, "setup start"},
                                              {false, "setup parameters"}, {false, "next tune"}},
                "queued commands arrived in the wrong order");

        WSClient full;
        for (int i = 0; i < 63; ++i) { require(full.queueString("control"), "fill the control queue"); }
        require(!full.queueBatch({"setup start", "setup parameters"}), "a setup group exceeded queue capacity");
        require(full.queueString("last control"), "a rejected setup group consumed capacity");
        require(!full.queueString("overflow"), "the control queue exceeded capacity");
    }

    void queuedCommandsDuringStalledWrite() {
        std::atomic<bool> release{false};
        Server srv([&](Peer& p, const Request& r, int) {
            accept101(p, r);
            const auto until = Clock::now() + std::chrono::seconds(2);
            while (!release && Clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/stalled"));
        require(c.waitFor([&] { return c.connected.load() == 1; }, 3000), "stalled write: no connection");
        require(ws.queueString(std::string(16 * 1024 * 1024, 'x')), "stalled write: enqueue large frame");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const auto t0 = Clock::now();
        const bool accepted = ws.queueString("new tune", "tune");
        const auto elapsed = msSince(t0);
        ws.stopSocket();
        release = true;
        run.join(2000, "stalled write: stop did not interrupt the writer");
        require(accepted && elapsed < 500, "stalled write blocked the command producer");
        requireNoError(run, "stalled write");
    }

    void refusedConnect() {
        uint16_t port = 0;
        {
            auto l = listenOnTestPort(port);
            l->close();
        }
        WSClient ws;
        ClientRun run;
        const auto t0 = Clock::now();
        run.start(ws, "ws://127.0.0.1:" + std::to_string(port) + "/x");
        run.join(8000, "refused connect: loop did not end");
        require(run.failed() && run.errorText().find("connect failed") != std::string::npos,
                "refused connect: expected 'connect failed', got '" + run.errorText() + "'");
        require(msSince(t0) < 5000, "refused connect: took " + std::to_string(msSince(t0)) + " ms");
    }

    void stopDuringHandshake() {
        Server srv([](Peer& p, const Request&, int) { p.drainUntilClosed(); }); // never answers
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/silent"));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto t0 = Clock::now();
        ws.stopSocket();
        run.join(4000, "stop during handshake: loop did not return");
        const long long ms = msSince(t0);
        requireNoError(run, "stop during handshake");
        require(ms < 2500, "stop during handshake: took " + std::to_string(ms) + " ms");
        require(c.connected == 0 && c.disconnected == 1, "stop during handshake: callbacks");
        std::printf("  stop during handshake: %lld ms\n", ms);
    }

    void stopStartTenTimes() {
        Server* self = nullptr;
        Server srv(echoHandler(self));
        self = &srv;
        WSClient ws;
        long long worst = 0;
        for (int i = 0; i < 10; i++) {
            Collector c;
            c.attach(ws);
            ws.reset();
            ClientRun run;
            run.start(ws, srv.url("/cycle"));
            require(c.waitFor([&] { return c.connected.load() == 1; }, 3000), "stop/start: no connect in cycle " + std::to_string(i));
            for (int k = 0; k < 5; k++) { ws.sendString("m" + std::to_string(k)); }
            require(c.waitFor([&] { return c.msgs.size() >= 5; }, 3000), "stop/start: echoes missing in cycle " + std::to_string(i));
            const auto t0 = Clock::now();
            ws.stopSocket();
            run.join(2000, "stop/start: loop did not stop");
            worst = std::max(worst, msSince(t0));
            requireNoError(run, "stop/start cycle " + std::to_string(i));
            require(c.disconnected == 1, "stop/start: onDisconnected count");
            bool threw = false;
            try { ws.sendString("late"); }
            catch (const std::exception&) { threw = true; }
            require(threw, "stop/start: send after the loop ended did not throw");
        }
        require(srv.waitHandled(10, 3000), "stop/start: server saw fewer than 10 sessions");
        std::printf("  stop/start x10: worst stop %lld ms\n", worst);
    }

    void sendWhileStreaming() {
        constexpr int kServerFrames = 3000;
        constexpr int kClientTexts = 500;
        std::atomic<int> textsInOrder{0};
        std::atomic<bool> outOfOrder{false};
        Server srv([&](Peer& p, const Request& r, int) {
            accept101(p, r);
            std::thread writer([&] {
                const std::string payload(1000, 'b');
                for (int i = 0; i < kServerFrames; i++) { p.send(frame(2, payload)); }
            });
            for (;;) {
                Frame f = readFrame(p);
                if (f.opcode < 0) { break; }
                if (f.opcode == 1) {
                    const int n = textsInOrder.load();
                    if (f.payload != "n" + std::to_string(n)) { outOfOrder = true; }
                    textsInOrder = n + 1;
                }
            }
            writer.join();
        });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/stream"));
        require(c.waitFor([&] { return c.connected.load() == 1; }, 3000), "stream: no connect");
        for (int i = 0; i < kClientTexts; i++) { ws.sendString("n" + std::to_string(i)); }
        require(c.waitFor([&] { return c.msgs.size() >= (size_t)kServerFrames; }, 10000),
                "stream: received " + std::to_string(c.count()) + " of " + std::to_string(kServerFrames) + " frames");
        const auto deadline = Clock::now() + std::chrono::seconds(5);
        while (textsInOrder < kClientTexts && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ws.stopSocket();
        run.join(2000, "stream: loop did not stop");
        requireNoError(run, "stream");
        require(textsInOrder == kClientTexts, "stream: server got " + std::to_string(textsInOrder.load()) + " texts");
        require(!outOfOrder, "stream: texts arrived out of order or corrupted");
    }

    struct ProxyScope {
        net::proxy::Config saved;
        explicit ProxyScope(const net::proxy::Config& c) : saved(net::proxy::config()) { net::proxy::setConfig(c); }
        ~ProxyScope() { net::proxy::setConfig(saved); }
    };

    net::proxy::Config manualProxy(const std::string& url, const std::string& user, const std::string& password) {
        net::proxy::Config c;
        c.mode = net::proxy::Mode::Manual;
        c.url = url;
        c.user = user;
        c.password = password;
        return c;
    }

    // ws:// through an authenticating HTTP proxy goes as a CONNECT tunnel.
    void throughProxy() {
        Server* self = nullptr;
        Server srv(echoHandler(self));
        self = &srv;
        test_proxy::HttpProxy proxy("alice", "secret", 24520);
        ProxyScope scope(manualProxy(proxy.url(), "alice", "secret"));
        WSClient ws;
        Collector c;
        c.attach(ws);
        ws.onConnected = [&] {
            ws.sendString("via proxy");
            c.markConnected();
        };
        ClientRun run;
        run.start(ws, srv.url("/echo"));
        require(c.waitFor([&] { return !c.msgs.empty(); }, 5000), "proxy: no echo; error '" + run.errorText() + "'");
        ws.stopSocket();
        run.join(2000, "proxy: loop did not stop");
        requireNoError(run, "proxy");
        require(c.msgs[0] == Message{ false, "via proxy" }, "proxy: echo differs");
        require(proxy.tunnels() == 1 && proxy.forwarded() == 0,
                "proxy: expected one CONNECT, got " + std::to_string(proxy.tunnels()) + " tunnels, " +
                std::to_string(proxy.forwarded()) + " forwarded");
    }

    void peerDropsTcp() {
        Server srv([](Peer& p, const Request& r, int) {
            accept101(p, r);
            p.send(frame(1, "x"));
            // return: the connection closes with no close frame
        });
        WSClient ws;
        Collector c;
        c.attach(ws);
        ClientRun run;
        run.start(ws, srv.url("/drop"));
        run.join(5000, "peer drop: loop did not end");
        requireNoError(run, "peer drop");
        require(c.msgs.size() == 1 && c.msgs[0] == Message{ false, "x" }, "peer drop: message before the drop");
        require(c.disconnected == 1 && ws.isStopped(), "peer drop: state");
    }

    void sendBeforeConnectThrows() {
        WSClient ws;
        bool threw = false;
        try { ws.sendString("early"); }
        catch (const std::exception&) { threw = true; }
        require(threw, "send before connect did not throw");
    }

    int live(std::string url, bool kiwi) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const size_t pos = url.find("{ts}");
        if (pos != std::string::npos) { url.replace(pos, 4, std::to_string(ms)); }
        WSClient ws;
        Collector c;
        c.attach(ws);
        ws.onConnected = [&] {
            ws.sendString(kiwi ? "SET auth t=kiwi p=#" : "websock_tests live");
            c.markConnected();
        };
        ClientRun run;
        const auto t0 = Clock::now();
        run.start(ws, url);
        const auto waitEnd = Clock::now() + std::chrono::seconds(15);
        while (Clock::now() < waitEnd && !run.done() &&
               !c.waitFor([&] { return !c.msgs.empty() || c.disconnected.load() > 0; }, 50)) {}
        const long long elapsed = msSince(t0);
        ws.stopSocket();
        run.join(5000, "live: loop did not stop");
        std::printf("url:       %s\neffective: %s\nconnected: %d  messages: %zu  first after %lld ms\n",
                    url.c_str(), ws.effectiveUrl().c_str(), c.connected.load(), c.msgs.size(), elapsed);
        if (!c.msgs.empty()) {
            const Message& m = c.msgs[0];
            std::string shown = m.data.substr(0, 100);
            for (char& ch : shown) { if ((unsigned char)ch < 0x20 || (unsigned char)ch > 0x7e) { ch = '.'; } }
            std::printf("first:     %s %zu bytes: %s\n", m.binary ? "binary" : "text", m.data.size(), shown.c_str());
        }
        if (run.failed()) { std::printf("error:     %s\n", run.errorText().c_str()); }
        return (!run.failed() && !c.msgs.empty()) ? 0 : 1;
    }

    // ---- KiwiSDRClient ----

    void putLE32(std::string& m, uint32_t v) {
        for (int i = 0; i < 4; i++) { m.push_back((char)(v >> (8 * i))); }
    }

    // A SND message: IQ (flag 0x08) or real, samples I = k, Q = -k.
    std::string sndPacket(uint8_t flags, uint32_t seq, uint16_t smeter, int count) {
        std::string m = "SND";
        m.push_back((char)flags);
        putLE32(m, seq);
        m.push_back((char)(smeter >> 8));
        m.push_back((char)(smeter & 0xff));
        const bool iq = (flags & KiwiSDRClient::kFlagIq) != 0;
        const bool le = (flags & KiwiSDRClient::kFlagLittleEndian) != 0;
        if (iq) {
            m.push_back((char)7);
            m.push_back((char)0);
            putLE32(m, 1000 + seq);
            putLE32(m, 500);
        }
        auto put16 = [&](int16_t v) {
            const uint16_t u = (uint16_t)v;
            if (le) { m.push_back((char)(u & 0xff)); m.push_back((char)(u >> 8)); }
            else { m.push_back((char)(u >> 8)); m.push_back((char)(u & 0xff)); }
        };
        for (int k = 0; k < count; k++) {
            put16((int16_t)k);
            if (iq) { put16((int16_t)-k); }
        }
        return m;
    }

    bool approxEqual(float a, float b) { return std::fabs(a - b) < 1e-6f; }

    void kiwiParseSnd() {
        KiwiSDRClient::SndPacket p;
        std::vector<dsp::complex_t> buf;
        require(KiwiSDRClient::parseSndPacket(sndPacket(0x0d, 7, 700, 512), p, buf), "IQ packet not parsed");
        require(p.iq && p.newFreq && !p.adcOverload && p.seq == 7 && p.count == 512, "IQ header: count " + std::to_string(p.count));
        require(approxEqual(p.rssiDbm, -57.0f) && p.lastGpsSolution == 7 && p.gpsSec == 1007 && p.gpsNsec == 500, "IQ S-meter / GPS fields");
        require(approxEqual(p.samples[5].re, 5 / 32767.0f) && approxEqual(p.samples[5].im, -5 / 32767.0f), "IQ big-endian samples");
        require(KiwiSDRClient::parseSndPacket(sndPacket(0x8a, 8, 0, 240), p, buf), "little-endian packet not parsed");
        require(p.count == 240 && p.adcOverload && !p.newFreq, "240-sample packet with overload");
        require(approxEqual(p.samples[239].re, 239 / 32767.0f) && approxEqual(p.samples[239].im, -239 / 32767.0f), "IQ little-endian samples");
        require(KiwiSDRClient::parseSndPacket(sndPacket(0x00, 9, 0, 512), p, buf), "real packet not parsed");
        require(!p.iq && p.count == 512 && approxEqual(p.samples[3].re, 3 / 32767.0f) && p.samples[3].im == 0.0f, "real samples");
        require(!KiwiSDRClient::parseSndPacket(sndPacket(0x18, 1, 0, 16), p, buf), "compressed packet accepted");
        require(!KiwiSDRClient::parseSndPacket(std::string("SND\x08\x01", 5), p, buf), "short packet accepted");
        require(!KiwiSDRClient::parseSndPacket(std::string("MSG audio_rate=12000"), p, buf), "MSG parsed as SND");
    }

    void kiwiRefusalText() {
        require(KiwiSDRClient::refusalText("too_busy", "4") == "server busy: all 4 channels are in use", "too_busy");
        require(KiwiSDRClient::refusalText("too_busy", "0") == "this receiver does not accept apps", "too_busy=0");
        require(KiwiSDRClient::refusalText("badp", "0").empty(), "badp=0 is not a refusal");
        require(KiwiSDRClient::refusalText("badp", "1").rfind("password required", 0) == 0, "badp=1");
        require(KiwiSDRClient::refusalText("badp", "9") == "server refused the connection (badp=9)", "unknown badp");
        require(!KiwiSDRClient::refusalText("monitor", "").empty() && !KiwiSDRClient::refusalText("down", "").empty(), "monitor / down");
        require(KiwiSDRClient::refusalText("audio_rate", "12000").empty(), "audio_rate is not a refusal");
        require(KiwiSDRClient::refusalText("ip_limit", "120,10.0.0.1") == "time limit for this address reached (120 min)", "ip_limit");
    }

    // A fake Kiwi: answers GET /VER and hands the SND websocket to session().
    // Commands the client sends are collected.
    struct FakeKiwi {
        std::mutex mtx;
        std::vector<std::string> commands;
        std::function<void(Peer&, FakeKiwi&, const std::string& path)> session;
        // The W/F websocket, served on a thread of its own: the server takes
        // one connection at a time, and SND connects while W/F is open.
        std::function<void(Peer&, FakeKiwi&)> wfSession;
        std::vector<std::thread> wfThreads;

        ~FakeKiwi() {
            for (auto& t : wfThreads) { t.join(); }
        }

        // Reads client frames until one starts with prefix; false on close.
        bool waitCommand(Peer& p, const std::string& prefix) {
            for (;;) {
                Frame f = readFrame(p);
                if (f.opcode < 0) { return false; }
                if (f.opcode != 1 && f.opcode != 2) { continue; }
                {
                    std::lock_guard<std::mutex> lock(mtx);
                    commands.push_back(f.payload);
                }
                if (f.payload.rfind(prefix, 0) == 0) { return true; }
            }
        }
        void drain(Peer& p) {
            for (;;) {
                Frame f = readFrame(p);
                if (f.opcode < 0 || f.opcode == 8) { return; }
                std::lock_guard<std::mutex> lock(mtx);
                commands.push_back(f.payload);
            }
        }
        bool sent(const std::string& command) {
            std::lock_guard<std::mutex> lock(mtx);
            return std::find(commands.begin(), commands.end(), command) != commands.end();
        }
        int indexOf(const std::string& prefix) {
            std::lock_guard<std::mutex> lock(mtx);
            for (size_t i = 0; i < commands.size(); i++) {
                if (commands[i].rfind(prefix, 0) == 0) { return (int)i; }
            }
            return -1;
        }

        Server::Handler handler() {
            return [this](Peer& p, const Request& r, int) {
                if (r.path == "/VER") {
                    const std::string body = "{\"maj\":1,\"min\":902,\"ts\":4611686213435808288}";
                    p.send("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                    return;
                }
                accept101(p, r);
                const std::string wf = "/W/F";
                if (wfSession && r.path.size() >= wf.size() && r.path.compare(r.path.size() - wf.size(), wf.size(), wf) == 0) {
                    auto owned = std::make_shared<Peer>(std::move(p));
                    wfThreads.emplace_back([this, owned] {
                        wfSession(*owned, *this);
                        owned->conn->close();
                    });
                    return;
                }
                session(p, *this, r.path);
            };
        }
    };

    void kiwiBlockedHosts() {
#ifdef SDRIAK_KIWISDR_ALLOW_PROXY
        for (const char* host : { "kiwisdr.com", "21234.proxy.kiwisdr.com" }) {
            require(!KiwiSDRClient::isBlockedHost(host), std::string("allowed build blocks ") + host);
        }
#else
        for (const char* host : { "kiwisdr.com", "proxy.kiwisdr.com", "21234.proxy.kiwisdr.com", "21991.proxy2.kiwisdr.com",
                                  "Name.Proxy.KiwiSDR.COM", "name.proxy.kiwisdr.com.", " name.proxy.kiwisdr.com " }) {
            require(KiwiSDRClient::isBlockedHost(host), std::string("not blocked: ") + host);
        }
#endif
        for (const char* host : { "", ".", "com", "127.0.0.1", "kiwisdr.local", "mykiwisdr.com", "hasenberg01.kiwisdr.ch",
                                  "kiwisdr.com.example.org", "a.proxy.rx-888.com", "kiwisdr.ddns.net" }) {
            require(!KiwiSDRClient::isBlockedHost(host), std::string("wrongly blocked: ") + host);
        }
    }

#ifndef SDRIAK_KIWISDR_ALLOW_PROXY
    // Runs one KiwiSDRClient session that must end as a refusal. Everything
    // but loopback is routed to a local server that stands in for the outside
    // world, so a request to a blocked host is counted and never leaves.
    void expectBlocked(const std::string& name, const std::string& hostPort, KiwiWaterfallClient* waterfall = nullptr) {
        Server outside([](Peer& p, const Request&, int) { respond(p, "404 Not Found"); });
        net::proxy::Config c = manualProxy("http://127.0.0.1:" + std::to_string(outside.port()), "", "");
        c.noProxy = "127.0.0.1";
        ProxyScope scope(c);

        KiwiSDRClient client;
        std::atomic<int> errors{0}, disconnects{0};
        client.waterfall = waterfall;
        client.init(hostPort);
        client.onError = [&](const std::string&) { errors++; };
        client.onDisconnected = [&] { disconnects++; };
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 8000 && client.running.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        const bool ended = !client.running.load();
        client.stop();
        require(ended, name + ": session still running");
        require(client.refusalReason().find("KiwiSDR proxy") != std::string::npos,
                name + ": refusal '" + client.refusalReason() + "'");
        require(client.getConnectionStatus().rfind("Refused: ", 0) == 0, name + ": status " + client.getConnectionStatus());
        require(errors.load() == 1 && disconnects.load() == 1, name + ": callbacks");
        require(outside.handled() == 0, name + ": " + std::to_string(outside.handled()) + " requests left for a blocked host");
    }

    void kiwiBlockedDirect() {
        expectBlocked("typed address", "21234.proxy.kiwisdr.com:8073");
    }

    void kiwiBlockedVerRedirect() {
        Server srv([](Peer& p, const Request&, int) {
            respond(p, "302 Found", "Location: http://21234.proxy.kiwisdr.com:8073/VER\r\n");
        });
        expectBlocked("/VER redirect", "127.0.0.1:" + std::to_string(srv.port()));
        require(srv.handled() == 1, "/VER redirect: " + std::to_string(srv.handled()) + " requests to the first host");
    }

    void kiwiBlockedSocketRedirect() {
        const auto handler = [](Peer& p, const Request& r, int) {
            if (r.path == "/VER") {
                const std::string body = "{\"ts\":4611686213435808288}";
                p.send("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                return;
            }
            respond(p, "307 Temporary Redirect", "Location: http://21234.proxy2.kiwisdr.com:8073" + r.path + "\r\n");
        };
        {
            Server srv(handler);
            expectBlocked("SND redirect", "127.0.0.1:" + std::to_string(srv.port()));
        }
        {
            Server srv(handler);
            KiwiWaterfallClient waterfall;
            expectBlocked("W/F redirect", "127.0.0.1:" + std::to_string(srv.port()), &waterfall);
        }
    }
#endif

    // An ordinary /VER redirect is still followed.
    void kiwiFollowsVerRedirect() {
        FakeKiwi kiwi;
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) { k.drain(p); };
        Server target(kiwi.handler());
        Server first([&](Peer& p, const Request& r, int) {
            respond(p, "307 Temporary Redirect", "Location: http://127.0.0.1:" + std::to_string(target.port()) + r.path + "\r\n");
        });
        KiwiSDRClient client;
        client.init("127.0.0.1:" + std::to_string(first.port()));
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 5000 && target.paths().size() < 2) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        client.stop();
        const auto paths = target.paths();
        require(paths.size() >= 2 && paths[0] == "/VER" && paths[1] == "/4611686213435808288/SND", "ver redirect: target paths");
        require(first.handled() == 1, "ver redirect: first host asked " + std::to_string(first.handled()) + " times");
    }

    void kiwiFakeSession() {
        FakeKiwi kiwi;
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) {
            if (!k.waitCommand(p, "SET compression=0")) { return; }
            p.send(frame(2, "MSG audio_init=0 audio_rate=20250"));
            if (!k.waitCommand(p, "SET AR OK")) { return; }
            p.send(frame(2, "MSG sample_rate=20250.880000 bandwidth=30000000"));
            if (!k.waitCommand(p, "SET mod=iq")) { return; }
            p.send(frame(2, sndPacket(0x0d, 0xfffffffdu, 700, 512))); // IQ + NEW_FREQ + LPF
            p.send(frame(2, sndPacket(0x08, 0xfffffffbu, 700, 512))); // late packet
            p.send(frame(2, sndPacket(0x08, 0xfffffffeu, 700, 512)));
            p.send(frame(2, sndPacket(0x08, 0xfffffffeu, 700, 512))); // duplicate
            p.send(frame(2, sndPacket(0x08, 0, 700, 512)));           // one missing at wraparound
            p.send(frame(2, sndPacket(0x0a, 1, 700, 512)));           // ADC overload
            k.drain(p);
        };
        Server srv(kiwi.handler());
        KiwiSDRClient client;
        std::atomic<int> samples{0};
        std::atomic<int> packets{0};
        std::atomic<int> newFreqPackets{0};
        std::atomic<bool> failed{false};
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_IQ); };
        client.onError = [&](const std::string&) { failed = true; };
        client.onPacket = [&](const KiwiSDRClient::SndPacket& p) {
            packets++;
            if (p.newFreq) { newFreqPackets++; }
        };
        client.onSamples = [&](const dsp::complex_t*, int n) { samples += n; };
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 5000 && samples.load() < 6 * 512 && !failed) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool wasConnected = client.connected.load();
        const int gaps = (int)client.seqGaps();
        const bool overload = client.adcOverloadRecent();
        const auto flavour = client.flavour();
        const double rate = client.sampleRate();
        const int audio = client.audioRate();
        client.stop();

        require(!failed, "fake kiwi: onError fired");
        require(wasConnected, "fake kiwi: never connected");
        const auto paths = srv.paths();
        require(paths.size() >= 2 && paths[0] == "/VER" && paths[1] == "/4611686213435808288/SND",
                "fake kiwi: paths " + (paths.size() >= 2 ? paths[0] + " " + paths[1] : std::string("missing")));
        require(samples.load() == 6 * 512 && packets.load() == 6, "fake kiwi: samples " + std::to_string(samples.load()));
        require(newFreqPackets.load() == 1, "fake kiwi: NEW_FREQ packets " + std::to_string(newFreqPackets.load()));
        require(gaps == 1, "fake kiwi: seq gaps " + std::to_string(gaps));
        require(overload, "fake kiwi: ADC overload not reported");
        require(flavour == KiwiSDRClient::Flavour::KiwiSDR, "fake kiwi: flavour");
        require(audio == 20250 && std::fabs(rate - 20250.88) < 1e-6, "fake kiwi: rates " + std::to_string(audio) + " " + std::to_string(rate));
        require(kiwi.sent("SET AR OK in=20250 out=48000"), "fake kiwi: SET AR OK did not use the server's rate");
        require(kiwi.sent("SET mod=iq low_cut=-10025 high_cut=10025 freq=14074.000"), "fake kiwi: passband not from the rate");
        const int auth = kiwi.indexOf("SET auth"), ar = kiwi.indexOf("SET AR OK"), agc = kiwi.indexOf("SET agc="),
                  mod = kiwi.indexOf("SET mod=iq");
        require(auth >= 0 && auth < ar && ar < agc && agc < mod, "fake kiwi: setup order auth < AR OK < agc < mod");
    }

    // sample_rate before audio_rate: the first tune goes out with the assumed
    // rate's passband and is repeated once the real rate is known.
    void kiwiLateAudioRate() {
        FakeKiwi kiwi;
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) {
            if (!k.waitCommand(p, "SET compression=0")) { return; }
            p.send(frame(2, "MSG sample_rate=20250.880000 bandwidth=30000000"));
            if (!k.waitCommand(p, "SET mod=iq")) { return; }
            p.send(frame(2, "MSG audio_init=0 audio_rate=20250"));
            k.drain(p);
        };
        Server srv(kiwi.handler());
        KiwiSDRClient client;
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_IQ); };
        client.start();
        const std::string wanted = "SET mod=iq low_cut=-10025 high_cut=10025 freq=14074.000";
        const auto t0 = Clock::now();
        while (msSince(t0) < 5000 && !kiwi.sent(wanted)) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        client.stop();
        require(kiwi.sent(wanted), "late audio_rate: the passband was not corrected");
    }

    // Narrow mode against a fake Kiwi: mono USB packets carrying a 1 700 Hz
    // tone (1 000 LSB) must come out as a complex tone at -800 Hz, scaled by
    // the gain compensation (30 against the reference 50: x10), mirror-free.
    void kiwiNarrowSession() {
        constexpr double kPi = 3.14159265358979323846;
        FakeKiwi kiwi;
        kiwi.session = [kPi](Peer& p, FakeKiwi& k, const std::string&) {
            if (!k.waitCommand(p, "SET compression=0")) { return; }
            p.send(frame(2, "MSG audio_init=0 audio_rate=12000"));
            if (!k.waitCommand(p, "SET AR OK")) { return; }
            p.send(frame(2, "MSG sample_rate=12000.000000 bandwidth=30000000"));
            if (!k.waitCommand(p, "SET mod=usb")) { return; }
            int n = 0;
            for (uint32_t seq = 0; seq < 40; seq++) {
                std::string m = "SND";
                m.push_back((char)0);   // mono, big-endian, uncompressed
                putLE32(m, seq);
                m.push_back((char)0x05);
                m.push_back((char)0xdc);
                for (int i = 0; i < 512; i++, n++) {
                    const auto v = (uint16_t)(int16_t)std::lround(1000.0 * std::cos(2.0 * kPi * 1700.0 * n / 12000.0));
                    m.push_back((char)(v >> 8));
                    m.push_back((char)(v & 0xff));
                }
                p.send(frame(2, m));
            }
            k.drain(p);
        };
        Server srv(kiwi.handler());
        KiwiSDRClient client;
        std::mutex mtx;
        std::vector<dsp::complex_t> got;
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_NARROW); };
        client.onSamples = [&](const dsp::complex_t* s, int n) {
            std::lock_guard<std::mutex> lock(mtx);
            got.insert(got.end(), s, s + n);
        };
        client.start();
        const auto t0 = Clock::now();
        auto count = [&] { std::lock_guard<std::mutex> lock(mtx); return got.size(); };
        // One packet stays held (a gain step may be flagged one packet late).
        while (msSince(t0) < 6000 && count() < 39 * 512) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        const int delay = client.outputDelaySamples();
        client.tune(14074000.0, KiwiSDRClient::TUNE_IQ);
        const auto t1 = Clock::now();
        const std::string iqAgc = "SET agc=0 hang=0 thresh=-100 slope=6 decay=1000 manGain=50";
        const std::string narrowAgc = "SET agc=0 hang=0 thresh=-100 slope=6 decay=1000 manGain=30";
        // Commands queue by key, so the connect-time AGC line can be replaced
        // by the narrow one before it is sent; what matters is that the IQ
        // line follows the narrow one.
        auto restored = [&] {
            std::lock_guard<std::mutex> lock(kiwi.mtx);
            const auto narrow = std::find(kiwi.commands.begin(), kiwi.commands.end(), narrowAgc);
            return narrow != kiwi.commands.end() && std::find(narrow, kiwi.commands.end(), iqAgc) != kiwi.commands.end();
        };
        while (msSince(t1) < 3000 && (kiwi.indexOf("SET mod=iq") < 0 || !restored())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        client.stop();

        require(kiwi.sent("SET mod=usb low_cut=100 high_cut=4900 freq=14071.500"), "narrow: tune line with the dial 2 500 Hz below");
        require(kiwi.sent(narrowAgc), "narrow: AGC off at manGain 30");
        require(kiwi.indexOf("SET mod=iq") >= 0 && restored(), "narrow: back to IQ restores the user's AGC line");
        require(delay > 0, "narrow: converter delay reported");
        std::lock_guard<std::mutex> lock(mtx);
        require(got.size() >= 39 * 512, "narrow: samples " + std::to_string(got.size()));
        auto amplitudeAt = [&](double hz) {
            const int n = 12000, start = (int)got.size() - n;
            std::complex<double> acc = 0.0;
            for (int i = start; i < (int)got.size(); i++) {
                acc += std::complex<double>(got[(size_t)i].re, got[(size_t)i].im) * std::polar(1.0, -2.0 * kPi * hz * i / 12000.0);
            }
            return std::abs(acc) / n;
        };
        const double expected = 10.0 * 1000.0 / 32767.0;
        const double main = amplitudeAt(-800.0), mirror = amplitudeAt(-4200.0);
        require(std::fabs(20.0 * std::log10(main / expected)) < 0.2,
                "narrow: tone at -800 Hz, " + std::to_string(20.0 * std::log10(main / expected)) + " dB off");
        require(20.0 * std::log10(mirror / main) < -60.0, "narrow: mirror " + std::to_string(20.0 * std::log10(mirror / main)) + " dB");
    }

    // Narrow gain range-keeper against a fake Kiwi that applies manGain the way
    // a real one does: from a packet boundary, with RESTART on that packet
    // (lateFlag false) or one packet later (true). Noise of 200 LSB at gain 30
    // is too strong, so the client steps the gain down; its output level must
    // not move across the steps.
    void kiwiNarrowGainSteps() {
        for (const bool lateFlag : { false, true }) {
            const std::string name = lateFlag ? "narrow gain, RESTART one packet late: " : "narrow gain, RESTART on the step: ";
            FakeKiwi kiwi;
            std::atomic<int> steps{0};
            std::atomic<int> received{0};   // packets the client has put out
            kiwi.session = [&](Peer& p, FakeKiwi& k, const std::string&) {
                if (!k.waitCommand(p, "SET compression=0")) { return; }
                p.send(frame(2, "MSG audio_init=0 audio_rate=12000"));
                if (!k.waitCommand(p, "SET AR OK")) { return; }
                p.send(frame(2, "MSG sample_rate=12000.000000 bandwidth=30000000"));
                if (!k.waitCommand(p, "SET mod=usb")) { return; }
                std::thread reader([&] { k.drain(p); });
                std::mt19937 rng(7);
                std::normal_distribution<double> g(0.0, 1.0);
                int serverGain = 30, pendingGain = -1, stepAt = -1, flagAt = -1;
                size_t seen = 0;
                for (int pkt = 0; pkt < 420; pkt++) {
                    {
                        std::lock_guard<std::mutex> lock(k.mtx);
                        for (; seen < k.commands.size(); seen++) {
                            const std::string& c = k.commands[seen];
                            const size_t at = c.find("manGain=");
                            if (c.rfind("SET agc=0", 0) == 0 && at != std::string::npos) { pendingGain = std::atoi(c.c_str() + at + 8); }
                            if (c == "SET reinit" && pendingGain >= 0) {
                                stepAt = pkt + 1;
                                flagAt = stepAt + (lateFlag ? 1 : 0);
                            }
                        }
                    }
                    if (pkt == stepAt) { serverGain = pendingGain; steps++; }
                    const double rms = 200.0 * std::pow(10.0, (serverGain - 30) / 20.0);
                    std::string m = "SND";
                    m.push_back((char)(pkt == flagAt ? KiwiSDRClient::kFlagRestart : 0));
                    putLE32(m, (uint32_t)pkt);
                    m.push_back((char)0x05);
                    m.push_back((char)0xdc);
                    for (int i = 0; i < 512; i++) {
                        const auto v = (uint16_t)(int16_t)std::clamp(std::lround(rms * g(rng)), -32767L, 32767L);
                        m.push_back((char)(v >> 8));
                        m.push_back((char)(v & 0xff));
                    }
                    p.send(frame(2, m));
                    // Faster than real time (the range-keeper counts samples), but
                    // never more than a few packets ahead of the client, which holds
                    // one back: it gives up on a step after 12 packets, so its
                    // commands must arrive within that many.
                    const auto sentAt = Clock::now();
                    while (received.load() < pkt - 2 && msSince(sentAt) < 1000) {
                        std::this_thread::sleep_for(std::chrono::microseconds(200));
                    }
                }
                reader.join();
            };
            Server srv(kiwi.handler());
            KiwiSDRClient client;
            std::mutex mtx;
            std::vector<double> packetDb;
            client.init("127.0.0.1:" + std::to_string(srv.port()));
            client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_NARROW); };
            client.onSamples = [&](const dsp::complex_t* x, int n) {
                double sum = 0.0;
                for (int i = 0; i < n; i++) { sum += (double)x[i].re * x[i].re + (double)x[i].im * x[i].im; }
                std::lock_guard<std::mutex> lock(mtx);
                packetDb.push_back(10.0 * std::log10(sum / n + 1e-30));
                received++;
            };
            client.start();
            const auto t0 = Clock::now();
            auto count = [&] { std::lock_guard<std::mutex> lock(mtx); return packetDb.size(); };
            while (msSince(t0) < 15000 && count() < 419) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            client.stop();

            require(steps.load() >= 2, name + "the client stepped the gain " + std::to_string(steps.load()) + " times");
            require(kiwi.indexOf("SET agc=0 hang=0 thresh=-100 slope=6 decay=1000 manGain=24") >= 0 && kiwi.sent("SET reinit"),
                    name + "manGain=24 and SET reinit sent");
            std::lock_guard<std::mutex> lock(mtx);
            require(packetDb.size() > 300, name + "packets " + std::to_string(packetDb.size()));
            // Skip the converter's start-up; then every packet within 2 dB of the median.
            std::vector<double> settled(packetDb.begin() + 4, packetDb.end());
            std::vector<double> sorted = settled;
            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            const double median = sorted[sorted.size() / 2];
            double worst = 0.0;
            for (double v : settled) { worst = std::max(worst, std::fabs(v - median)); }
            require(worst < 2.0, name + "output level moved by " + std::to_string(worst) + " dB across the steps");
        }
    }

    void kiwiFakeTooBusy() {
        FakeKiwi kiwi;
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) {
            if (!k.waitCommand(p, "SET compression=0")) { return; }
            p.send(frame(2, "MSG too_busy=4"));
            k.drain(p);
        };
        Server srv(kiwi.handler());
        KiwiSDRClient client;
        std::mutex mtx;
        std::string error;
        std::atomic<bool> disconnected{false};
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.onError = [&](const std::string& e) {
            std::lock_guard<std::mutex> lock(mtx);
            error = e;
        };
        client.onDisconnected = [&] { disconnected = true; };
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 5000 && !disconnected) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const std::string status = client.getConnectionStatus();
        client.stop();
        require(disconnected, "too_busy: the client did not close");
        {
            std::lock_guard<std::mutex> lock(mtx);
            require(error == "server busy: all 4 channels are in use", "too_busy: onError '" + error + "'");
        }
        require(client.getConnectionStatus() == "Refused: server busy: all 4 channels are in use",
                "too_busy: status after stop '" + client.getConnectionStatus() + "' (before: '" + status + "')");
        require(!client.connected, "too_busy: connected");
    }

    // ---- KiwiWaterfallClient ----

    // A W/F message: x_bin, zoom, seq, then 1 024 bins of one value.
    std::string wfPacket(uint32_t xBin, uint32_t zoom, uint32_t seq, uint8_t value) {
        std::string m = "W/F";
        m.push_back('\0');
        putLE32(m, xBin);
        putLE32(m, zoom);
        putLE32(m, seq);
        m.append((size_t)KiwiWaterfallClient::kBins, (char)value);
        return m;
    }

    // KiwiSDR's waterfall encoder (rx/csdr/ima_adpcm.cpp, encode_ima_adpcm_u8_e8)
    // written out again: kKiwiPad copies of the first bin, then the bins, fresh
    // state per line. recon receives what a correct decoder must reproduce.
    std::string kiwiAdpcmLine(const std::vector<uint8_t>& bins, std::vector<uint8_t>& recon) {
        static const int step[89] = { 7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50,
            55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449,
            494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749,
            3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
            15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767 };
        static const int adjust[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };
        std::vector<uint8_t> in((size_t)KiwiWaterfallClient::kAdpcmPad, bins[0]);
        in.insert(in.end(), bins.begin(), bins.end());
        int prev = 0, index = 0;
        auto encode = [&](int sample) {
            int diff = sample - prev, st = step[index], code = 0;
            if (diff < 0) { code = 8; diff = -diff; }
            if (diff >= st) { code |= 4; diff -= st; }
            st >>= 1;
            if (diff >= st) { code |= 2; diff -= st; }
            st >>= 1;
            if (diff >= st) { code |= 1; }
            const int s0 = step[index];
            int d = s0 >> 3;
            if (code & 1) { d += s0 >> 2; }
            if (code & 2) { d += s0 >> 1; }
            if (code & 4) { d += s0; }
            prev = std::clamp(prev + ((code & 8) ? -d : d), 0, 255);
            index = std::clamp(index + adjust[code], 0, 88);
            return code;
        };
        std::string out;
        recon.clear();
        for (size_t i = 0; i + 1 < in.size(); i += 2) {
            const int lo = encode(in[i]);
            const int loValue = prev;
            const int hi = encode(in[i + 1]);
            out.push_back((char)(lo | (hi << 4)));
            if (i >= (size_t)KiwiWaterfallClient::kAdpcmPad) { recon.push_back((uint8_t)loValue); recon.push_back((uint8_t)prev); }
        }
        return out;
    }

    void kiwiDecompressWf() {
        // A noise floor with a strong carrier: the case ADPCM handles worst.
        std::vector<uint8_t> bins(KiwiWaterfallClient::kBins), recon;
        for (int i = 0; i < KiwiWaterfallClient::kBins; i++) {
            bins[(size_t)i] = (uint8_t)(140 + (i * 7919) % 9 + (std::abs(i - 600) < 3 ? 60 : 0));
        }
        const std::string packed = kiwiAdpcmLine(bins, recon);
        require(packed.size() == 517, "ADPCM line of 517 bytes, as live Kiwis send");
        std::vector<uint8_t> out(packed.size() * 2);
        const int n = KiwiWaterfallClient::decompress(reinterpret_cast<const uint8_t*>(packed.data()), (int)packed.size(), out.data(), (int)out.size());
        require(n == KiwiWaterfallClient::kBins, "1024 bins after the pad, got " + std::to_string(n));
        require(std::equal(recon.begin(), recon.end(), out.begin()), "decoded bins equal the encoder's reconstruction");
        int worst = 0;
        for (int i = 0; i < 590; i++) { worst = std::max(worst, std::abs((int)out[(size_t)i] - (int)bins[(size_t)i])); }
        require(worst <= 6, "noise floor within 6 dB before the carrier, worst " + std::to_string(worst));
        require(KiwiWaterfallClient::decompress(out.data(), 5, out.data(), (int)out.size()) == 0, "line shorter than the pad");
        require(KiwiWaterfallClient::decompress(reinterpret_cast<const uint8_t*>(packed.data()), (int)packed.size(), out.data(), 100) == 0,
                "capacity below 2 * bytes");
    }

    void kiwiParseWf() {
        KiwiWaterfallClient::Frame f;
        const std::string msg = wfPacket(82399, 10 | KiwiWaterfallClient::kFlagCompressed, 77, 200);
        require(KiwiWaterfallClient::parseFrame(msg, f), "W/F frame not parsed");
        require(f.xBin == 82399 && f.zoom == 10 && f.seq == 77 && f.count == 1024, "W/F header");
        require((f.flags & KiwiWaterfallClient::kFlagCompressed) != 0, "W/F compressed flag");
        require(!KiwiWaterfallClient::parseFrame(std::string("W/F\0\1\2", 6), f), "short W/F accepted");
        require(!KiwiWaterfallClient::parseFrame(sndPacket(0x08, 1, 0, 16), f), "SND parsed as W/F");

        KiwiWaterfallClient::Setup setup;  // 30 MHz, zoom_max 14, wf_cal -13
        // research 8.3: zoom 10, x_bin 82 399 is 147.34 kHz.
        require(std::fabs(KiwiWaterfallClient::frameStartHz(setup, 82399) - 147340.0) < 10.0, "W/F start");
        require(KiwiWaterfallClient::zoomSpanHz(setup, 0) == 30e6 && KiwiWaterfallClient::zoomSpanHz(setup, 3) == 3.75e6, "W/F span");
        require(approxEqual(KiwiWaterfallClient::binDbm(setup, 200), -68.0f), "W/F dBm");
        setup.bandwidthHz = 32e6;
        require(KiwiWaterfallClient::zoomSpanHz(setup, 1) == 16e6, "W/F span from the reported bandwidth");
    }

    // SND as on a real Kiwi, short: rates, then one IQ packet per tune.
    void fakeSndSession(Peer& p, FakeKiwi& k) {
        if (!k.waitCommand(p, "SET compression=0")) { return; }
        p.send(frame(2, "MSG audio_init=0 audio_rate=12000"));
        if (!k.waitCommand(p, "SET AR OK")) { return; }
        p.send(frame(2, "MSG sample_rate=11998.902088 bandwidth=30000000"));
        if (!k.waitCommand(p, "SET mod=iq")) { return; }
        p.send(frame(2, sndPacket(0x0d, 0, 700, 512)));
        k.drain(p);
    }

    // W/F opens first, gets its setup and the view commands, delivers
    // frames; SND follows on the same ts.
    void kiwiFakeWaterfall() {
        FakeKiwi kiwi;
        kiwi.wfSession = [](Peer& p, FakeKiwi& k) {
            if (!k.waitCommand(p, "SERVER DE CLIENT sdriak W/F")) { return; }
            p.send(frame(2, "MSG center_freq=15000000 bandwidth=30000000 adc_clk_nom=66666600"));
            p.send(frame(2, "MSG wf_fft_size=1024 wf_fps=23 wf_fps_max=23 zoom_max=14 zoom_cap=11 rx_chans=4 wf_chans=4 wf_chans_real=4 wf_cal=-13 wf_setup"));
            if (!k.waitCommand(p, "SET zoom=")) { return; }
            for (uint32_t i = 0; i < 2; i++) { p.send(frame(2, wfPacket(82399, 10, 5 + i, 200))); }
            // One line as the server compresses it: header, then 517 ADPCM bytes.
            std::string m = wfPacket(82399, 10 | KiwiWaterfallClient::kFlagCompressed, 7, 200).substr(0, 16);
            std::vector<uint8_t> recon;
            m += kiwiAdpcmLine(std::vector<uint8_t>(KiwiWaterfallClient::kBins, 200), recon);
            p.send(frame(2, m));
            k.drain(p);
        };
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) { fakeSndSession(p, k); };
        Server srv(kiwi.handler());

        KiwiWaterfallClient wf;
        std::atomic<int> frames{0};
        std::atomic<bool> frameOk{true};
        wf.onFrame = [&](const KiwiWaterfallClient::Frame& f) {
            // The compressed line decodes to values near 200 (the predictor
            // climbs from 0 through the pad).
            if (f.zoom != 10 || f.xBin != 82399 || f.count != 1024 || std::abs((int)f.bins[0] - 200) > 8 || std::abs((int)f.bins[1023] - 200) > 8) {
                frameOk = false;
            }
            frames++;
        };
        KiwiSDRClient client;
        std::atomic<int> samples{0};
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.waterfall = &wf;
        client.waterfallSpeed = 3;
        client.waterfallCfKhz = 14074.0;
        client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_IQ); };
        client.onSamples = [&](const dsp::complex_t*, int n) { samples += n; };
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 8000 && (samples.load() < 512 || frames.load() < 3)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const bool available = wf.available();
        const auto setup = wf.setup();
        client.stop();

        const auto paths = srv.paths();
        require(paths.size() >= 3 && paths[1] == "/4611686213435808288/W/F" && paths[2] == "/4611686213435808288/SND",
                "waterfall: paths " + (paths.size() >= 3 ? paths[1] + " " + paths[2] : std::string("missing")));
        require(available, "waterfall: not available");
        require(frames.load() == 3 && frameOk, "waterfall: frames " + std::to_string(frames.load()));
        require(samples.load() == 512, "waterfall: SND samples " + std::to_string(samples.load()));
        require(setup.zoomMax == 14 && setup.zoomCap == 11 && setup.wfChans == 4 && setup.wfCalDb == -13.0 && setup.bandwidthHz == 30e6,
                "waterfall: setup fields");
        require(kiwi.sent("SET auth t=kiwi p=") && kiwi.sent("SET wf_speed=3") && kiwi.sent("SET interp=13") &&
                kiwi.sent("SET wf_comp=1") && kiwi.sent("SET zoom=0 cf=14074.000"), "waterfall: setup commands");
        require(!wf.available(), "waterfall: still available after stop");
    }

    bool noWebUiPath(const std::vector<std::string>& paths) {
        return std::none_of(paths.begin(), paths.end(), [](const std::string& p) { return p.rfind("/kiwi/", 0) == 0; });
    }

    // The owner admits no apps: the Kiwi upgrades the connection and never
    // sends anything. The session ends as a refusal, without trying the web
    // UI's path.
    void kiwiNoAppSlot() {
        for (const bool withWaterfall : { false, true }) {
            const std::string name = withWaterfall ? "no slot, W/F + SND: " : "no slot, SND: ";
            FakeKiwi kiwi;
            kiwi.wfSession = [](Peer& p, FakeKiwi& k) { k.drain(p); };
            kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) { k.drain(p); };
            Server srv(kiwi.handler());
            KiwiWaterfallClient wf;
            KiwiSDRClient client;
            std::atomic<int> connects{0}, errors{0}, disconnects{0};
            client.init("127.0.0.1:" + std::to_string(srv.port()));
            client.waterfall = withWaterfall ? &wf : nullptr;
            client.onConnected = [&] { connects++; };
            client.onError = [&](const std::string&) { errors++; };
            client.onDisconnected = [&] { disconnects++; };
            client.start();
            const auto t0 = Clock::now();
            while (msSince(t0) < 10000 && client.running.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            const bool ended = !client.running.load();
            client.stop();
            const auto paths = srv.paths();
            require(ended, name + "session still running");
            require(client.refusalReason().find("does not accept apps") != std::string::npos, name + "refusal '" + client.refusalReason() + "'");
            require(connects.load() == 0 && errors.load() == 1 && disconnects.load() == 1, name + "callbacks");
            require(paths.size() == (withWaterfall ? 3u : 2u) && noWebUiPath(paths), name + std::to_string(paths.size()) + " requests");
        }
    }

    void kiwiStatusPage() {
        using Client = KiwiSDRClient;
        const auto refusal = [](const std::string& body) {
            const auto status = Client::parseStatus(body);
            require(status.has_value(), "status page not recognised: " + body);
            return Client::statusRefusal(*status);
        };
        require(refusal("status=active\noffline=no\nname=a=b\nusers=1\nusers_max=4\next_api=4\npreempt=0\n").empty(), "status: open receiver refused");
        require(refusal("status=private\r\nusers=0\r\nusers_max=4\r\next_api=2\r\n").empty(), "status: private receiver refused");
        require(refusal("users=1\nusers_max=4\n").empty(), "status: missing ext_api refused");
        require(refusal("users=1\nusers_max=4\next_api=0\n").find("does not accept apps") != std::string::npos, "status: ext_api 0");
        require(refusal("users=4\nusers_max=4\next_api=4\n") == Client::refusalText("too_busy", "4"), "status: full");
        require(refusal("users=4\nusers_max=4\next_api=4\npreempt=1\n").empty(), "status: preemptable channel");
        require(refusal("users=0\nusers_max=4\noffline=yes\n") == Client::refusalText("down", ""), "status: offline");
        for (const char* body : { "", "<html><body>Kiwi bridge OK</body></html>", "users=x\nusers_max=4\n", "users=1\n" }) {
            require(!Client::parseStatus(body), std::string("status: accepted ") + body);
        }
        for (const char* host : { "127.0.0.1", "10.1.2.3", "192.168.1.5", "172.16.0.1", "172.31.255.1", "169.254.1.1", "localhost",
                                  "kiwisdr", "kiwisdr.local", "KIWI.LAN.", "[::1]", "::1", "[fe80::1]", "fd12:3456::1" }) {
            require(Client::isLocalAddress(host), std::string("not local: ") + host);
        }
        for (const char* host : { "", "8.8.8.8", "172.32.0.1", "172.15.0.1", "192.169.1.1", "100.64.0.1", "kiwi.example.org", "10.example.org",
                                  "1.2.3.4.5", "[2001:db8::1]", "fd.example.org", "notlocal.org" }) {
            require(!Client::isLocalAddress(host), std::string("wrongly local: ") + host);
        }
    }

    // A public receiver, reached through a local server in the role of an
    // HTTP proxy: plain requests carry the absolute URL, websockets arrive
    // as CONNECT.
    void kiwiStatusBeforeSocket() {
        struct Case { const char* name; const char* status; const char* reason; const char* firstSocket; };
        const Case cases[] = {
            { "closed to apps", "users=0\nusers_max=4\next_api=0\n", "does not accept apps", "" },
            { "full", "users=4\nusers_max=4\next_api=4\n", "all 4 channels", "" },
            { "offline", "offline=yes\nusers=0\nusers_max=4\next_api=4\n", "server is down", "" },
            { "one connection", "users=0\nusers_max=4\next_api=1\n", nullptr, "/SND" },
            { "open", "users=0\nusers_max=4\next_api=4\n", nullptr, "/W/F" },
            { "no status page", nullptr, nullptr, "/W/F" },
            { "forbidden", "403", "HTTP 403", "" },
        };
        for (const Case& test : cases) {
            const std::string name = std::string("status, ") + test.name + ": ";
            const std::string wanted = test.firstSocket;
            std::mutex mtx;
            std::vector<std::string> sockets;
            Server outside([&](Peer& p, const Request& r, int) {
                const auto reply = [&](const std::string& body) {
                    p.send("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                };
                if (r.path == "http://kiwi.example.org:8073/VER") { reply("{\"ts\":4611686213435808288}"); }
                else if (r.path == "http://kiwi.example.org:8073/status" && test.status) {
                    if (std::string(test.status) == "403") { respond(p, "403 Forbidden"); }
                    else { reply(test.status); }
                }
                else if (r.path == "kiwi.example.org:8073") {
                    p.send("HTTP/1.1 200 Connection established\r\n\r\n");
                    const Request tunnelled = readRequest(p);
                    {
                        std::lock_guard<std::mutex> lock(mtx);
                        sockets.push_back(tunnelled.path);
                    }
                    respond(p, "404 Not Found");
                }
                else { respond(p, "404 Not Found"); }
            });
            ProxyScope scope(manualProxy("http://127.0.0.1:" + std::to_string(outside.port()), "", ""));
            KiwiWaterfallClient wf;
            KiwiSDRClient client;
            std::atomic<int> errors{0}, disconnects{0};
            client.waterfall = &wf;
            client.init("kiwi.example.org:8073");
            client.onError = [&](const std::string&) { errors++; };
            client.onDisconnected = [&] { disconnects++; };
            client.start();
            const auto t0 = Clock::now();
            while (msSince(t0) < 8000 && client.running.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            const bool ended = !client.running.load();
            client.stop();
            require(ended, name + "session still running");
            std::lock_guard<std::mutex> lock(mtx);
            if (test.reason) {
                require(client.refusalReason().find(test.reason) != std::string::npos, name + "refusal '" + client.refusalReason() + "'");
                require(errors.load() == 1 && disconnects.load() == 1, name + "callbacks");
                require(sockets.empty(), name + "a channel was requested");
                continue;
            }
            require(client.refusalReason().empty(), name + "refused: " + client.refusalReason());
            require(!sockets.empty() && sockets[0].size() > wanted.size() &&
                    sockets[0].compare(sockets[0].size() - wanted.size(), wanted.size(), wanted) == 0,
                    name + "first socket " + (sockets.empty() ? "none" : sockets[0]));
            if (wanted == "/SND") {
                require(wf.unavailableReason().find("one connection") != std::string::npos, name + "waterfall reason '" + wf.unavailableReason() + "'");
            }
        }
    }

    // One slot: W/F takes it, SND is dropped in silence. The client gives the
    // slot up and gets the signal, with no disconnect reported in between.
    void kiwiOneAppSlot() {
        FakeKiwi kiwi;
        std::atomic<bool> wfOpen{false};
        kiwi.wfSession = [&](Peer& p, FakeKiwi& k) {
            wfOpen = true;
            if (k.waitCommand(p, "SERVER DE CLIENT sdriak W/F")) {
                p.send(frame(2, "MSG bandwidth=30000000 zoom_max=14 zoom_cap=11 wf_chans=4 wf_cal=-13 wf_setup"));
                k.drain(p);
            }
            wfOpen = false;
        };
        std::atomic<int> dropped{0};
        kiwi.session = [&](Peer& p, FakeKiwi& k, const std::string&) {
            if (wfOpen) {
                dropped++;
                k.drain(p);
                return;
            }
            fakeSndSession(p, k);
        };
        Server srv(kiwi.handler());
        KiwiWaterfallClient wf;
        KiwiSDRClient client;
        std::atomic<int> samples{0}, disconnects{0}, errors{0};
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.waterfall = &wf;
        client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_IQ); };
        client.onDisconnected = [&] { disconnects++; };
        client.onError = [&](const std::string&) { errors++; };
        client.onSamples = [&](const dsp::complex_t*, int n) { samples += n; };
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 10000 && samples.load() < 512 && client.running.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const int early = disconnects.load() + errors.load();
        const bool available = wf.available();
        const std::string reason = wf.unavailableReason();
        client.stop();
        require(samples.load() == 512, "one slot: samples " + std::to_string(samples.load()) + ", refusal '" + client.refusalReason() + "'");
        require(dropped.load() == 1 && early == 0, "one slot: dropped " + std::to_string(dropped.load()) + ", callbacks " + std::to_string(early));
        require(!available && reason.find("one connection") != std::string::npos, "one slot: waterfall reason '" + reason + "'");
        require(noWebUiPath(srv.paths()), "one slot: web UI path used");
    }

    void kiwiFakeWaterfallOnly() {
        FakeKiwi kiwi;
        kiwi.wfSession = [](Peer& p, FakeKiwi& k) {
            if (!k.waitCommand(p, "SERVER DE CLIENT sdriak W/F")) { return; }
            p.send(frame(2, "MSG bandwidth=30000000 zoom_max=14 zoom_cap=11 wf_setup"));
            if (!k.waitCommand(p, "SET zoom=0")) { return; }
            p.send(frame(2, wfPacket(0, 0, 1, 200)));
            if (!k.waitCommand(p, "SET zoom=2")) { return; }
            for (uint32_t i = 2; i <= 11; ++i) { p.send(frame(2, wfPacket(0, 0, i, 200))); }
            k.drain(p);
        };
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) {
            if (!k.waitCommand(p, "SET compression=0")) { return; }
            p.send(frame(2, "MSG sample_rate=12000"));
            if (!k.waitCommand(p, "SET mod=iq")) { return; }
            k.drain(p);
        };
        Server srv(kiwi.handler());
        KiwiWaterfallClient wf;
        std::atomic<int> rows{0};
        std::atomic<bool> constantHeaders{true};
        wf.onFrame = [&](const KiwiWaterfallClient::Frame& f) {
            if (f.zoom != 0 || f.xBin != 0) { constantHeaders = false; }
            ++rows;
        };
        KiwiSDRClient client;
        std::atomic<int> iqSamples{0};
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.waterfall = &wf;
        client.onConnected = [&] { client.tune(7100000.0, KiwiSDRClient::TUNE_IQ); };
        client.onSamples = [&](const dsp::complex_t*, int count) { iqSamples += count; };
        client.start();
        const auto t0 = Clock::now();
        while (!rows && msSince(t0) < 3000) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        wf.setView(2, 7100.0);
        while (msSince(t0) < 4000 && (rows < 11 || kiwi.indexOf("SET mod=iq") < 0)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        client.stop();
        require(rows == 11 && constantHeaders, "bridge waterfall must keep its reported zoom and origin");
        require(kiwi.indexOf("SET mod=iq") >= 0 && iqSamples == 0, "waterfall availability must not imply IQ");
    }

    // No waterfall channel: the session goes on with SND alone.
    void kiwiFakeWaterfallBusy() {
        FakeKiwi kiwi;
        kiwi.wfSession = [](Peer& p, FakeKiwi& k) {
            if (!k.waitCommand(p, "SERVER DE CLIENT sdriak W/F")) { return; }
            p.send(frame(2, "MSG too_busy=4"));
            k.drain(p);
        };
        kiwi.session = [](Peer& p, FakeKiwi& k, const std::string&) { fakeSndSession(p, k); };
        Server srv(kiwi.handler());

        KiwiWaterfallClient wf;
        KiwiSDRClient client;
        std::atomic<int> samples{0};
        std::atomic<bool> failed{false};
        client.init("127.0.0.1:" + std::to_string(srv.port()));
        client.waterfall = &wf;
        client.onConnected = [&] { client.tune(14074000.0, KiwiSDRClient::TUNE_IQ); };
        client.onError = [&](const std::string&) { failed = true; };
        client.onSamples = [&](const dsp::complex_t*, int n) { samples += n; };
        client.start();
        const auto t0 = Clock::now();
        while (msSince(t0) < 8000 && samples.load() < 512) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const std::string reason = wf.unavailableReason();
        client.stop();
        require(samples.load() == 512 && !failed, "waterfall busy: SND did not carry on");
        require(!wf.available(), "waterfall busy: available");
        require(reason == "server busy: all 4 channels are in use", "waterfall busy: reason '" + reason + "'");
    }

    int kiwiClient(const std::string& hostPort) {
        KiwiSDRClient client;
        std::atomic<int> samples{0};
        std::atomic<bool> connected{false};
        std::atomic<bool> failed{false};
        client.onConnected = [&] { connected = true; };
        client.onError = [&](const std::string&) { failed = true; };
        client.onSamples = [&](const dsp::complex_t*, int n) { samples += n; };
        client.init(hostPort);
        const auto t0 = Clock::now();
        client.start();
        client.tune(14074000.0, KiwiSDRClient::TUNE_IQ);
        bool tuned = false;
        while (msSince(t0) < 15000 && samples.load() < 12000 && !failed) {
            if (connected && !tuned) {
                client.tune(14074000.0, KiwiSDRClient::TUNE_IQ);
                tuned = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const long long elapsed = msSince(t0);
        const std::string status = client.getConnectionStatus();
        const std::string eff = client.wsClient.effectiveUrl();
        const char* flavour = client.flavour() == KiwiSDRClient::Flavour::KiwiSDR          ? "KiwiSDR"
                              : client.flavour() == KiwiSDRClient::Flavour::KiwiCompatible ? "Kiwi-compatible"
                                                                                           : "unknown";
        std::printf("host:      %s\neffective: %s\nconnected: %d  samples: %d  after %lld ms\nstatus:    %s\n"
                    "server:    %s, audio_rate %d, sample_rate %.6f, seq gaps %llu, RSSI %.1f dBm\n",
                    hostPort.c_str(), eff.c_str(), (int)connected.load(), samples.load(), elapsed, status.c_str(),
                    flavour, client.audioRate(), client.sampleRate(), (unsigned long long)client.seqGaps(), client.rssiDbm());
        client.stop();
        return (connected && samples.load() > 0) ? 0 : 1;
    }
}

namespace {
    // Live: one session, 7 s IQ then 7 s narrow, tuned 1 kHz below a steady
    // carrier; prints the carrier and noise levels of both, which must agree
    // when the narrow gain compensation is right.
    int kiwiNarrowLive(const std::string& hostPort, double carrierKhz) {
        constexpr double kPi = 3.14159265358979323846;
        KiwiSDRClient client;
        std::mutex mtx;
        std::vector<dsp::complex_t> iq, narrow;
        std::atomic<bool> connected{false}, inNarrow{false};
        const double tune = (carrierKhz - 1.0) * 1e3;
        client.init(hostPort);
        client.onConnected = [&] { connected = true; client.tune(tune, KiwiSDRClient::TUNE_IQ); };
        client.onSamples = [&](const dsp::complex_t* x, int n) {
            std::lock_guard<std::mutex> lock(mtx);
            (inNarrow ? narrow : iq).insert((inNarrow ? narrow : iq).end(), x, x + n);
        };
        client.start();
        const auto t0 = Clock::now();
        bool switched = false;
        while (msSince(t0) < 16000) {
            if (connected && !switched && msSince(t0) > 8000) {
                { std::lock_guard<std::mutex> lock(mtx); inNarrow = true; }
                client.tune(tune, KiwiSDRClient::TUNE_NARROW);
                switched = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const double fs = client.audioRate();
        client.stop();
        // 1 024-point Hann DFT averaged over the last 4 s of each part.
        auto spectrum = [&](const std::vector<dsp::complex_t>& x, std::vector<double>& p) {
            constexpr int N = 1024;
            p.assign(N, 0.0);
            const int blocks = std::min((int)(4.0 * fs) / N, (int)x.size() / N - 1);
            if (blocks < 4) { return false; }
            std::vector<std::complex<double>> tw(N);
            for (int k = 0; k < N; k++) { tw[(size_t)k] = std::polar(1.0, -2.0 * kPi * k / N); }
            for (int b = 0; b < blocks; b++) {
                const size_t off = x.size() - (size_t)(blocks - b) * N;
                for (int k = 0; k < N; k++) {
                    std::complex<double> acc = 0.0;
                    for (int i = 0; i < N; i++) {
                        const double w = 0.5 - 0.5 * std::cos(2.0 * kPi * i / N);
                        acc += std::complex<double>(x[off + (size_t)i].re, x[off + (size_t)i].im) * w * tw[(size_t)((size_t)k * (size_t)i % N)];
                    }
                    p[(size_t)k] += std::norm(acc) / blocks;
                }
            }
            return true;
        };
        auto report = [&](const char* name, const std::vector<dsp::complex_t>& x) {
            std::vector<double> p;
            if (!spectrum(x, p)) { std::printf("%s: too few samples (%zu)\n", name, x.size()); return; }
            const int N = (int)p.size();
            auto bin = [&](double hz) { return ((int)std::lround(hz / fs * N) + N) % N; };
            int peak = bin(1000.0);
            for (int d = -8; d <= 8; d++) { if (p[(size_t)bin(1000.0 + d * fs / N)] > p[(size_t)peak]) { peak = bin(1000.0 + d * fs / N); } }
            double carrier = 0.0;
            for (int d = -2; d <= 2; d++) { carrier += p[(size_t)((peak + d + N) % N)]; }
            std::vector<double> floor;
            for (double hz = -2000.0; hz <= 2000.0; hz += fs / N) {
                if (std::fabs(hz - 1000.0) > 150.0) { floor.push_back(p[(size_t)bin(hz)]); }
            }
            std::nth_element(floor.begin(), floor.begin() + floor.size() / 2, floor.end());
            const double noise = floor[floor.size() / 2];
            std::printf("%-7s %zu samples: carrier %.1f dB at %+.0f Hz, noise floor %.1f dB per bin, carrier over noise %.1f dB\n", name, x.size(),
                        10.0 * std::log10(carrier), ((peak > N / 2 ? peak - N : peak) * fs / N), 10.0 * std::log10(noise),
                        10.0 * std::log10(carrier / noise));
        };
        std::lock_guard<std::mutex> lock(mtx);
        std::printf("host %s, carrier %.3f kHz, tuned %.3f kHz, %.0f S/s\n", hostPort.c_str(), carrierKhz, tune / 1e3, fs);
        report("IQ", iq);
        report("narrow", narrow);
        return (iq.empty() || narrow.empty()) ? 1 : 0;
    }

    // Live: narrow mode started at manGain 50, where HF noise is far above
    // 50 LSB, so the range-keeper steps the gain down; prints the output level
    // per second, which must not jump at the steps.
    int kiwiNarrowGainLive(const std::string& hostPort, double tuneKhz) {
        KiwiSDRClient client;
        std::mutex mtx;
        std::vector<std::pair<double, double>> perSecond;   // (seconds, level dB)
        double sum = 0.0;
        int count = 0;
        std::atomic<bool> connected{false};
        client.init(hostPort);
        client.setNarrowGain(50);
        client.onConnected = [&] { connected = true; client.tune(tuneKhz * 1e3, KiwiSDRClient::TUNE_NARROW); };
        const auto t0 = Clock::now();
        client.onSamples = [&](const dsp::complex_t* x, int n) {
            std::lock_guard<std::mutex> lock(mtx);
            for (int i = 0; i < n; i++) { sum += (double)x[i].re * x[i].re + (double)x[i].im * x[i].im; }
            count += n;
            if (count >= 12000) {
                perSecond.emplace_back(msSince(t0) / 1000.0, 10.0 * std::log10(sum / count + 1e-30));
                sum = 0.0;
                count = 0;
            }
        };
        client.start();
        while (msSince(t0) < 30000) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
        client.stop();
        std::lock_guard<std::mutex> lock(mtx);
        std::printf("host %s, narrow at %.3f kHz, started at manGain 50\n", hostPort.c_str(), tuneKhz);
        for (const auto& [t, db] : perSecond) { std::printf("  %5.1f s  %6.2f dB\n", t, db); }
        return perSecond.empty() ? 1 : 0;
    }

    int kiwiWaterfall(const std::string& hostPort, double tuneKhz, bool plain) {
        struct ZoomStats {
            int frames = 0;
            int compressed = 0;
            uint32_t xBin = 0;
            int peakBin = 0;
            float peakDbm = -999.0f;
            double meanDbm = 0.0;
        };
        std::mutex mtx;
        std::map<int, ZoomStats> stats;
        KiwiWaterfallClient wf;
        wf.onFrame = [&](const KiwiWaterfallClient::Frame& f) {
            const auto setup = wf.setup();
            std::lock_guard<std::mutex> lock(mtx);
            ZoomStats& z = stats[f.zoom];
            z.frames++;
            if (f.flags & KiwiWaterfallClient::kFlagCompressed) { z.compressed++; }
            z.xBin = f.xBin;
            double sum = 0.0;
            for (int i = 0; i < f.count; i++) {
                const float dbm = KiwiWaterfallClient::binDbm(setup, f.bins[i]);
                sum += dbm;
                if (dbm > z.peakDbm) { z.peakDbm = dbm; z.peakBin = i; }
            }
            z.meanDbm = sum / f.count;
        };
        wf.setCompression(!plain);
        KiwiSDRClient client;
        std::atomic<int> samples{0};
        std::atomic<bool> connected{false};
        client.init(hostPort);
        client.waterfall = &wf;
        client.waterfallCfKhz = tuneKhz;
        client.onConnected = [&] { connected = true; };
        client.onSamples = [&](const dsp::complex_t*, int n) { samples += n; };
        client.start();
        const auto t0 = Clock::now();
        bool tuned = false, zoomed = false;
        while (msSince(t0) < 14000) {
            if (connected && !tuned) {
                client.tune(tuneKhz * 1e3, KiwiSDRClient::TUNE_IQ);
                tuned = true;
            }
            if (tuned && !zoomed && msSince(t0) > 6000) {
                wf.setView(8, tuneKhz - client.frequencyOffsetHz() / 1e3);
                zoomed = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        const auto setup = wf.setup();
        std::printf("host:      %s\nwaterfall: %s%s\n", hostPort.c_str(), wf.available() ? "available" : "unavailable ",
                    wf.unavailableReason().c_str());
        std::printf("setup:     zoom_max %d zoom_cap %d wf_chans %d wf_cal %.1f bandwidth %.0f\n",
                    setup.zoomMax, setup.zoomCap, setup.wfChans, setup.wfCalDb, setup.bandwidthHz);
        std::printf("snd:       connected %d, %d samples, RSSI %.1f dBm, freq_offset %lld Hz\n", (int)connected.load(),
                    samples.load(), client.rssiDbm(), (long long)client.frequencyOffsetHz());
        {
            std::lock_guard<std::mutex> lock(mtx);
            for (const auto& [zoom, z] : stats) {
                const double start = KiwiWaterfallClient::frameStartHz(setup, z.xBin);
                const double span = KiwiWaterfallClient::zoomSpanHz(setup, zoom);
                std::printf("zoom %2d:   %d frames (%d compressed), start %.3f kHz span %.3f kHz, mean %.1f dBm, peak %.1f dBm at %.3f kHz\n",
                            zoom, z.frames, z.compressed, start / 1e3, span / 1e3, z.meanDbm, z.peakDbm,
                            (start + (z.peakBin + 0.5) * span / KiwiWaterfallClient::kBins) / 1e3);
            }
        }
        const bool ok = connected && samples.load() > 0 && !stats.empty();
        client.stop();
        return ok ? 0 : 1;
    }
}

int main(int argc, char** argv) {
    // Unbuffered, so the log up to a crash survives.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && std::string(argv[1]) == "--kiwi-client") {
        if (argc >= 4 && std::string(argv[3]) == "--via-test-proxy") {
            test_proxy::HttpProxy proxy("alice", "secret", 24540);
            ProxyScope scope(manualProxy(proxy.url(), "alice", "secret"));
            const int rc = kiwiClient(argv[2]);
            std::printf("test proxy: %d tunnels, %d forwarded, %d answered 407\n",
                        proxy.tunnels(), proxy.forwarded(), proxy.rejected());
            for (const auto& t : proxy.targets()) { std::printf("  %s\n", t.c_str()); }
            return (rc == 0 && proxy.tunnels() > 0) ? 0 : 1;
        }
        return kiwiClient(argv[2]);
    }
    if (argc >= 4 && std::string(argv[1]) == "--kiwi-narrow-gain") {
        return kiwiNarrowGainLive(argv[2], std::atof(argv[3]));
    }
    if (argc >= 4 && std::string(argv[1]) == "--kiwi-narrow") {
        return kiwiNarrowLive(argv[2], std::atof(argv[3]));
    }
    if (argc >= 3 && std::string(argv[1]) == "--kiwi-waterfall") {
        return kiwiWaterfall(argv[2], argc >= 4 ? std::atof(argv[3]) : 10000.0, argc >= 5 && std::string(argv[4]) == "plain");
    }
    if (argc >= 3 && std::string(argv[1]) == "--live") {
        return live(argv[2], argc >= 4 && std::string(argv[3]) == "--kiwi");
    }

    // --group websocket | kiwi | kiwi-refusal runs a part of the offline cases.
    std::string wantedGroup;
    if (argc > 1) {
        if (argc != 3 || std::string(argv[1]) != "--group") {
            std::fprintf(stderr, "unknown arguments\n");
            return 2;
        }
        wantedGroup = argv[2];
        if (wantedGroup == "kiwi") { firstTestPort = 24640; }
        else if (wantedGroup == "kiwi-refusal") { firstTestPort = 24660; }
    }
    const auto groupOf = [](const std::string& name) -> std::string {
        if (name.rfind("kiwi: ", 0) != 0) { return "websocket"; }
        return name == "kiwi: no app slot is a refusal" ? "kiwi-refusal" : "kiwi";
    };

    // Offline cases talk to loopback only: start without any proxy, whatever
    // this machine's settings are.
    net::proxy::Config direct;
    direct.mode = net::proxy::Mode::None;
    net::proxy::setConfig(direct);

    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(120));
        hang("whole test run exceeded 120 s");
    }).detach();

    const std::pair<const char*, void (*)()> tests[] = {
        { "send before connect", sendBeforeConnectThrows },
        { "echo text/binary/300 kB", echoTextBinaryLarge },
        { "fragments, ping, close", fragmentsPingAndClose },
        { "redirects keep path case", redirectsKeepPathCase },
        { "redirect to site root", redirectToRootKeepsEndpoint },
        { "redirect cap", redirectCap },
        { "refused upgrade", refusedUpgrade },
        { "missing upgrade response and redirect secrets", missingUpgradeResponseAndRedirectSecrets },
        { "queued commands keep order", queuedCommandsKeepOrder },
        { "queued commands during a stalled write", queuedCommandsDuringStalledWrite },
        { "refused connect", refusedConnect },
        { "stop during handshake", stopDuringHandshake },
        { "stop/start x10", stopStartTenTimes },
        { "send while streaming", sendWhileStreaming },
        { "peer drops TCP", peerDropsTcp },
        { "through an authenticating proxy", throughProxy },
        { "kiwi: SND packet parsing", kiwiParseSnd },
        { "kiwi: refusal text", kiwiRefusalText },
        { "kiwi: blocked host names", kiwiBlockedHosts },
#ifndef SDRIAK_KIWISDR_ALLOW_PROXY
        { "kiwi: blocked host typed", kiwiBlockedDirect },
        { "kiwi: /VER redirect to a blocked host", kiwiBlockedVerRedirect },
        { "kiwi: socket redirect to a blocked host", kiwiBlockedSocketRedirect },
#endif
        { "kiwi: /VER redirect followed", kiwiFollowsVerRedirect },
        { "kiwi: fake server session", kiwiFakeSession },
        { "kiwi: audio_rate after sample_rate", kiwiLateAudioRate },
        { "kiwi: narrow mode, mono USB to IQ", kiwiNarrowSession },
        { "kiwi: narrow gain steps undone in the stream", kiwiNarrowGainSteps },
        { "kiwi: fake server too_busy", kiwiFakeTooBusy },
        { "kiwi: status page and local addresses", kiwiStatusPage },
        { "kiwi: status page read before a channel is taken", kiwiStatusBeforeSocket },
        { "kiwi: no app slot is a refusal", kiwiNoAppSlot },
        { "kiwi: one app slot goes to SND", kiwiOneAppSlot },
        { "kiwi: parse W/F frame", kiwiParseWf },
        { "kiwi: decode an ADPCM W/F line", kiwiDecompressWf },
        { "kiwi: fake server waterfall", kiwiFakeWaterfall },
        { "kiwi: waterfall-only bridge and constant zoom headers", kiwiFakeWaterfallOnly },
        { "kiwi: fake server waterfall busy", kiwiFakeWaterfallBusy },
    };
    int failures = 0;
    int selected = 0;
    for (const auto& [name, fn] : tests) {
        if (!wantedGroup.empty() && groupOf(name) != wantedGroup) { continue; }
        selected++;
        const auto t0 = Clock::now();
        try {
            fn();
            std::printf("PASS %s (%lld ms)\n", name, msSince(t0));
        }
        catch (const std::exception& e) {
            std::printf("FAIL %s: %s\n", name, e.what());
            failures++;
        }
        std::fflush(stdout);
    }
    if (!selected) {
        std::fprintf(stderr, "no test in group '%s'\n", wantedGroup.c_str());
        return 2;
    }
    return failures == 0 ? 0 : 1;
}
