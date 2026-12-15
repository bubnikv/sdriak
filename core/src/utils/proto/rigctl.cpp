#include "rigctl.h"
#include <math.h>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <fmt/format.h>

namespace net::rigctl {
    namespace {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        constexpr auto kCommandTimeout = 3s;
        constexpr int kReplyPollMs = 25;

        void checkWait(Socket& socket, const std::atomic<bool>& cancelled,
                       Clock::time_point deadline, const char* timeoutMessage) {
            if (cancelled) { throw std::runtime_error("Rigctl request cancelled"); }
            if (!socket.isOpen()) { throw std::runtime_error("Rigctl peer disconnected"); }
            if (Clock::now() >= deadline) { throw std::runtime_error(timeoutMessage); }
        }

        int parseStatusReply(std::string_view line) {
            constexpr std::string_view whitespace = " \t\r";
            const auto start = line.find_first_not_of(whitespace);
            if (start != std::string_view::npos) { line.remove_prefix(start); }
            if (line.size() < 5 || line.substr(0, 4) != "RPRT" || whitespace.find(line[4]) == std::string_view::npos) {
                throw std::runtime_error("Invalid Rigctl status reply");
            }
            const auto codeStart = line.find_first_not_of(whitespace, 4);
            const auto codeEnd = line.find_last_not_of(whitespace);
            if (codeStart == std::string_view::npos) { throw std::runtime_error("Invalid Rigctl status code"); }
            auto code = line.substr(codeStart, codeEnd - codeStart + 1);
            if (code.front() == '+') {
                code.remove_prefix(1);
                if (code.empty() || code.front() < '0' || code.front() > '9') {
                    throw std::runtime_error("Invalid Rigctl status code");
                }
            }
            int result;
            const auto parsed = std::from_chars(code.data(), code.data() + code.size(), result);
            if (parsed.ec != std::errc() || parsed.ptr != code.data() + code.size()) {
                throw std::runtime_error("Invalid Rigctl status code");
            }
            return result;
        }

        // Whole-token number parsers for peer text: false instead of the
        // exception std::stoi/std::stod would throw out of the read path.
        bool parseInt(const std::string& text, int& value) {
            const char* end = text.data() + text.size();
            const auto parsed = std::from_chars(text.data(), end, value);
            return parsed.ec == std::errc() && parsed.ptr == end;
        }

        bool parseDouble(const std::string& text, double& value) {
            std::istringstream parser(text);
            parser.imbue(std::locale::classic());
            return (parser >> value) && (parser >> std::ws).eof() && std::isfinite(value);
        }
    }

    Client::Client(std::shared_ptr<Socket> sock) {
        this->sock = sock;
    }

    Client::~Client() {
        close();
    }

    bool Client::isOpen() {
        return sock->isOpen();
    }

    void Client::close() {
        sock->close();
    }

    double Client::getFreq() {
        return getFloat("f");
    }

    int Client::getFreq(double& freq, const std::atomic<bool>& cancelled) {
        const auto reply = exchangeLine("f\n", cancelled);
        if (reply.compare(0, 4, "RPRT") == 0) {
            const int code = parseStatusReply(reply);
            if (code != 0) { return code; }
            throw std::runtime_error("Rigctl frequency reply is missing its value");
        }
        std::istringstream parser(reply);
        parser.imbue(std::locale::classic());
        double value;
        if (!(parser >> value) || !(parser >> std::ws).eof() || !std::isfinite(value) || value < 0.0) {
            throw std::runtime_error("Invalid Rigctl frequency reply");
        }
        freq = value;
        return 0;
    }

    int Client::setFreq(double freq) {
        try {
            const std::atomic<bool> cancelled{false};
            return setFreq(freq, cancelled);
        }
        catch (const std::exception&) {
            close();
            return -1;
        }
    }

    int Client::setFreq(double freq, const std::atomic<bool>& cancelled) {
        if (!std::isfinite(freq)) { throw std::runtime_error("Invalid Rigctl frequency"); }
        return parseStatusReply(exchangeLine(fmt::format("F {:.6f}\n", freq), cancelled));
    }

    std::string Client::exchangeLine(const std::string& command, const std::atomic<bool>& cancelled) {
        const auto deadline = Clock::now() + kCommandTimeout;
        // Clear any idle data that arrived since the worker last polled.
        for (;;) {
            checkWait(*sock, cancelled, deadline, "Rigctl command send timed out");
            if (checkIdle()) { break; }
        }
        for (size_t offset = 0; offset < command.size();) {
            checkWait(*sock, cancelled, deadline, "Rigctl command send timed out");
            const auto* data = reinterpret_cast<const uint8_t*>(command.data() + offset);
            const int count = sock->send(data, command.size() - offset);
            if (count > 0) { offset += count; }
            else { std::this_thread::sleep_for(2ms); }
        }

        std::array<char, 64> reply;
        size_t size = 0;
        while (size < reply.size()) {
            checkWait(*sock, cancelled, deadline, "Rigctl reply timed out");
            const int count = sock->recv(reinterpret_cast<uint8_t*>(reply.data() + size), reply.size() - size,
                                         false, kReplyPollMs);
            if (count < 0 && sock->isOpen()) { throw std::runtime_error("Could not read the Rigctl reply"); }
            if (count <= 0) { continue; }
            size += count;
            const std::string_view bytes(reply.data(), size);
            const auto first = bytes.find_first_not_of(" \t\r\n");
            if (first == std::string_view::npos) {
                size = 0;
                continue;
            }
            const auto end = bytes.find('\n', first);
            if (end != std::string_view::npos) {
                if (bytes.substr(end + 1).find_first_not_of(" \t\r\n") != std::string_view::npos) {
                    throw std::runtime_error("Unexpected data after the Rigctl reply");
                }
                return std::string(bytes.substr(first, end - first));
            }
        }
        throw std::runtime_error("Rigctl reply exceeded 64 bytes");
    }

    bool Client::checkIdle() {
        std::array<uint8_t, 512> discarded;
        // Bound each pass even if the peer keeps sending unsolicited data.
        for (int i = 0; i < 16; ++i) {
            if (sock->recv(discarded.data(), discarded.size(), false, net::NONBLOCKING) <= 0) {
                if (!sock->isOpen()) { throw std::runtime_error("Rigctl peer disconnected"); }
                return true;
            }
        }
        return false;
    }

    // TODO: get/setMode

    // TODO: get/setVFO

    double Client::getRIT() {
        return getFloat("j");
    }

    int Client::setRIT(double rit) {
        return setFloat("J", rit);
    }

    double Client::getXIT() {
        return getFloat("z");
    }

    int Client::setXIT(double rit) {
        return setFloat("Z", rit);
    }

    int Client::getPTT() {
        return getInt("t");
    }

    int Client::setPTT(bool ptt) {
        return setInt("T", ptt);
    }

    // TODO: get/setSplitVFO

    double Client::getSplitFreq() {
        return getFloat("i");
    }

    int Client::setSplitFreq(double splitFreq) {
        return setFloat("I", splitFreq);
    }

    // TODO: get/setSplitMode

    int Client::getAntenna() {
        return getInt("y");
    }

    int Client::setAntenna(int ant) {
        return setInt("Y", ant);
    }

    // TODO: sendMorse

    int Client::getDCD() {
        return getInt("\x8B");
    }

    // TODO: get/setRepeaterShift

    double Client::getRepeaterOffset() {
        return getFloat("o");
    }

    int Client::setRepeaterOffset(double offset) {
        return setFloat("O", offset);
    }

    double Client::getCTCSSTone() {
        return (double)getInt("c") / 10.0;
    }

    int Client::setCTCSSTone(double tone) {
        return setInt("C", (int)round(tone * 10.0));
    }

    // TODO: get/setDCSCode

    double Client::getCTCSSSquelch() {
        return getFloat("\x91");
    }

    int Client::setCTCSSSquelch(double squelch) {
        return setFloat("\x90", squelch);
    }

    // TODO: get/setDCSSquelch

    double Client::getTuningStep() {
        return getFloat("n");
    }

    int Client::setTuningStep(double step) {
        return setFloat("N", step);
    }

    // TODO: A bunch of other shit

    int Client::setBank(int bank) {
        return setInt("B", bank);
    }

    int Client::getMem() {
        return getInt("e");
    }

    int Client::setMem(int mem) {
        return setInt("E", mem);
    }

    int recvLine(std::shared_ptr<net::Socket> sock, std::vector<std::string>& args) {
        // Read line
        std::string line = "";
        int err = sock->recvline(line, 0, 1000);
        if (err <= 0) { return err; }

        // Split
        for (size_t i = 0; i < line.size(); i++) {
            // Skip spaces
            for (; i < line.size() && line[i] == ' '; i++);
            if (i == line.size()) { break; }

            // Read part
            std::string part = "";
            for (; i < line.size() && line[i] != ' '; i++) { part += line[i]; }
            args.push_back(part);
        }

        return args.size();
    }

    int Client::recvStatus() {
        // Read line
        std::vector<std::string> args;
        int err = recvLine(sock, args);
        if (err != 2) { return -1; }
        
        // Check format
        if (args[0] != "RPRT") { return -1; }

        // Decode status
        int status;
        return parseInt(args[1], status) ? status : -1;
    }

    int Client::getInt(std::string cmd) {
        // Send command
        sock->sendstr(cmd + "\n");

        // Read line
        std::vector<std::string> args;
        int err = recvLine(sock, args);
        if (err != 1) { return -1; }

        // Decode the value
        int value;
        return parseInt(args[0], value) ? value : -1;
    }
    
    int Client::setInt(std::string cmd, int value) {
        // Send command
        sock->sendstr(fmt::format("{} {}\n", cmd, value));

        // Receive status
        return recvStatus();
    }

    double Client::getFloat(std::string cmd) {
        // Send command
        sock->sendstr(cmd + "\n");

        // Read line
        std::vector<std::string> args;
        int err = recvLine(sock, args);
        if (err != 1) { return -1; }

        // Decode the value
        double value;
        return parseDouble(args[0], value) ? value : -1;
    }

    int Client::setFloat(std::string cmd, double value) {
        // Send command
        sock->sendstr(fmt::format("{} {:.6f}\n", cmd, value));

        // Receive status
        return recvStatus();
    }

    std::string Client::getString(std::string cmd) {
        // TODO
        return "";
    }

    int Client::setString(std::string cmd, std::string value) {
        // TODO
        return -1;
    }

    std::shared_ptr<Client> connect(std::string host, int port, int timeoutMs) {
        return std::make_shared<Client>(net::connect(host, port, timeoutMs));
    }

    Server::Server(std::shared_ptr<net::Listener> listener) {
        this->listener = listener;
        listenThread = std::thread(&Server::listenWorker, this);
    }

    Server::~Server() {
        stop();
    }

    bool Server::listening() {
        return listener && listener->listening();
    }

    void Server::stop() {
        // Wake the threads, never close under them: a descriptor closed while
        // another thread is inside select()/recv()/send() on it may be reused
        // by an unrelated open before that call runs. Each thread closes what
        // it uses once it has woken up and left its I/O.
        stopping = true;
        if (listener) { listener->shutdown(); }
        if (listenThread.joinable()) { listenThread.join(); }
        if (listener) { listener->stop(); }

        std::vector<std::shared_ptr<ClientSession>> stoppedSessions;
        {
            std::lock_guard<std::mutex> lck(sessionsMtx);
            stoppedSessions.swap(sessions);
        }
        for (auto& session : stoppedSessions) {
            if (session->socket) { session->socket->shutdown(); }
        }
        for (auto& session : stoppedSessions) {
            if (session->worker.joinable()) { session->worker.join(); }
        }
    }

    void Server::listenWorker() {
        while (!stopping.load()) {
            reapSessions();

            // Wait for new client
            // A finite wait lets this same thread reap completed client
            // workers. This avoids retaining one native thread handle per
            // disconnected client until another client happens to arrive.
            auto sock = listener->accept(NULL, 1000);
            if (!sock) {
                if (stopping.load() || !listener->listening()) { break; }
                continue;
            }
            if (stopping.load()) {
                sock->close();
                break;
            }

            auto session = std::make_shared<ClientSession>(std::move(sock));
            try {
                session->worker = std::thread(&Server::acceptWorker, this, session);
                std::lock_guard<std::mutex> lck(sessionsMtx);
                sessions.push_back(session);
            }
            catch (...) {
                session->socket->shutdown();
                if (session->worker.joinable()) { session->worker.join(); }
                session->socket->close();
                stopping = true;
                listener->stop();
                break;
            }
        }
        reapSessions();
    }

    void Server::acceptWorker(std::shared_ptr<ClientSession> session) {
        auto sock = session->socket;
        try {
            while (true) {
                // Receive command
                std::vector<std::string> args;
                int argCount = recvLine(sock, args);
                if (argCount <= 0) {
                    // 0 is also the 1 s receive timeout or a blank line. Only
                    // a closed socket (EOF, error, stop()) ends the session;
                    // the timeout just lets this thread notice `stopping`.
                    if (stopping.load() || !sock->isOpen()) { break; }
                    continue;
                }

                // Parse command
                std::string cmd = args[0];
                if (cmd == "f" || cmd == "\\get_freq") {
                    double freq = 0;
                    int res = getFreqHandler ? getFreqHandler(freq) : -1;
                    if (!res) {
                        sendFloat(sock, freq);
                    }
                    else {
                        sendStatus(sock, res);
                    }
                }
                else if (cmd == "F" || cmd == "\\set_freq") {
                    int res = -1;
                    if (setFreqHandler && args.size() == 2) {
                        try { res = setFreqHandler(std::stod(args[1])); }
                        catch (...) { res = -1; }
                    }
                    sendStatus(sock, res);
                }
                else {
                    // Return error
                    sendStatus(sock, -1);
                }
            }
        }
        catch (...) {
            // A handler belongs to application code. Do not let an exception
            // escape a networking thread and terminate the process.
        }
        sock->close();
        session->done.store(true, std::memory_order_release);
    }

    void Server::reapSessions() {
        std::vector<std::shared_ptr<ClientSession>> finished;
        {
            std::lock_guard<std::mutex> lck(sessionsMtx);
            for (auto it = sessions.begin(); it != sessions.end();) {
                if ((*it)->done.load(std::memory_order_acquire)) {
                    finished.push_back(std::move(*it));
                    it = sessions.erase(it);
                }
                else {
                    ++it;
                }
            }
        }
        for (auto& session : finished) {
            if (session->worker.joinable()) { session->worker.join(); }
        }
    }

    void Server::sendStatus(std::shared_ptr<Socket> sock, int status) {
        sock->sendstr(fmt::format("RPRT {}\n", status));
    }

    void Server::sendInt(std::shared_ptr<Socket> sock, int value) {
        sock->sendstr(fmt::format("{}\n", value));
    }

    void Server::sendFloat(std::shared_ptr<Socket> sock, double value) {
        sock->sendstr(fmt::format("{:.6f}\n", value));
    }

    std::shared_ptr<Server> listen(std::string host, int port) {
        return std::make_shared<Server>(net::listen(std::move(host), port));
    }
}
