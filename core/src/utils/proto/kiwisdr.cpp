#include "kiwisdr.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <locale>
#include <sstream>
#include <stdexcept>

#include <json.hpp>
#include <fmt/format.h>

#include "utils/ascii.h"
#include "utils/flog.h"
#include "utils/proto/curl_http.h"
#include "utils/proto/kiwisdr_wf.h"
#include "utils/proto/kiwisdr_narrow.h"
#include "utils/url.h"

namespace {
    double parseDouble(const std::string& value) {
        std::istringstream iss(value);
        iss.imbue(std::locale::classic());
        double v = 0.0;
        iss >> v;
        return iss ? v : 0.0;
    }

    uint32_t readLE32(const uint8_t* b) {
        return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    }

    int16_t readS16(const uint8_t* b, bool littleEndian) {
        const uint16_t v = littleEndian ? (uint16_t)(b[0] | (b[1] << 8)) : (uint16_t)((b[0] << 8) | b[1]);
        return (int16_t)v;
    }

    // Retune with no NEW_FREQ packet after this long: the server does not
    // set the flag (UberSDR).
    constexpr auto kNewFreqTimeout = std::chrono::seconds(2);
    // Without audio_rate / sample_rate after this long, go live on the
    // defaults rather than wait forever on a server that never sends them.
    constexpr auto kRateTimeout = std::chrono::seconds(5);
    // Not a single message after this long: the owner's limit on connections
    // by apps (ext_api in the directory) is reached. A Kiwi drops such a
    // connection without saying so. The web UI's path /kiwi/<ts>/ is exempt
    // from the limit and must not be used to get around it.
    constexpr auto kSilenceTimeout = std::chrono::seconds(3);
    // For the Kiwi to free the slot of a closed connection.
    constexpr auto kSlotReleaseDelay = std::chrono::seconds(1);

    constexpr const char* kNoAppsText = "this receiver does not accept apps";
    constexpr const char* kNoAppSlotText = "this receiver does not accept apps, or all its app slots are in use";

    constexpr const char* kForbiddenText = "this receiver refuses this address or app (HTTP 403)";
    constexpr const char* kOneConnectionText = "this receiver admits one connection of this app";
    constexpr const char* kBlockedHostText =
        "only reachable through the KiwiSDR proxy, which does not accept this app; use the receiver's web page";

    // Ends the session as a refusal, not as a connection error.
    struct RefusedError : std::runtime_error {
        using std::runtime_error::runtime_error;
    };
    struct BlockedHostError : RefusedError {
        BlockedHostError() : RefusedError(kBlockedHostText) {}
    };

    // GET that checks every redirect target before contacting it.
    // options.timeoutMs covers the whole chain.
    net::http::CurlResponse getChecked(std::string url, net::http::CurlRequestOptions options) {
        using namespace std::chrono;
        options.followRedirects = false;
        const auto deadline = steady_clock::now() + milliseconds(options.timeoutMs);
        for (int redirectsLeft = options.maxRedirects;; redirectsLeft--) {
            KiwiSDRClient::requireAllowedUrl(url);
            auto response = net::http::curlGet(url, options);
            if (response.redirectUrl.empty()) { return response; }
            if (redirectsLeft <= 0) { throw std::runtime_error("too many redirects"); }
            const std::string origin = net::http::urlOrigin(response.redirectUrl);
            if (!ascii::startsWithIgnoreCase(origin, "http://") && !ascii::startsWithIgnoreCase(origin, "https://")) {
                throw std::runtime_error("redirect to an unsupported URL");
            }
            const auto left = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (left <= 0) { throw std::runtime_error("timed out following redirects"); }
            options.timeoutMs = (int)left;
            url = response.redirectUrl;
        }
    }
}

bool KiwiSDRClient::isBlockedHost(const std::string& host) {
#ifdef SDRIAK_KIWISDR_ALLOW_PROXY
    (void)host;
    return false;
#else
    static const std::string kDomain = "kiwisdr.com";
    std::string name = ascii::trim(host);
    // "name." is the same host, written as an absolute DNS name.
    while (!name.empty() && name.back() == '.') { name.pop_back(); }
    if (name.size() < kDomain.size()) { return false; }
    const size_t prefix = name.size() - kDomain.size();
    return ascii::equalsIgnoreCase(name.substr(prefix), kDomain) && (prefix == 0 || name[prefix - 1] == '.');
#endif
}

bool KiwiSDRClient::isLocalAddress(const std::string& host) {
    std::string name = ascii::trim(host);
    if (name.size() > 1 && name.front() == '[' && name.back() == ']') { name = name.substr(1, name.size() - 2); }
    while (!name.empty() && name.back() == '.') { name.pop_back(); }
    if (name.empty()) { return false; }
    if (name.find(':') != std::string::npos) {
        // ::1, link-local fe80::/10, unique local fc00::/7
        if (name == "::1") { return true; }
        const size_t colon = name.find(':');
        if (colon != 4) { return false; }
        const unsigned long group = std::strtoul(name.substr(0, colon).c_str(), nullptr, 16);
        return (group & 0xffc0) == 0xfe80 || (group & 0xfe00) == 0xfc00;
    }
    unsigned a = 0, b = 0, c = 0, d = 0;
    char rest = 0;
    if (std::sscanf(name.c_str(), "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &rest) == 4) {
        return a == 127 || a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31) || (a == 169 && b == 254);
    }
    if (name.find('.') == std::string::npos) { return true; }
    for (const std::string suffix : { ".local", ".lan", ".home.arpa" }) {
        if (name.size() > suffix.size() && ascii::equalsIgnoreCase(name.substr(name.size() - suffix.size()), suffix)) { return true; }
    }
    return false;
}

std::optional<KiwiSDRClient::ServerStatus> KiwiSDRClient::parseStatus(const std::string& body) {
    ServerStatus status;
    std::istringstream lines(body);
    std::string line;
    const auto number = [](const std::string& value, int fallback) {
        char* end = nullptr;
        const long v = std::strtol(value.c_str(), &end, 10);
        return end == value.c_str() || v < 0 || v > 1000000 ? fallback : (int)v;
    };
    while (std::getline(lines, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) { continue; }
        const std::string key = line.substr(0, eq);
        const std::string value = ascii::trim(line.substr(eq + 1));
        if (key == "offline") { status.offline = value == "yes"; }
        else if (key == "users") { status.users = number(value, -1); }
        else if (key == "users_max") { status.usersMax = number(value, -1); }
        else if (key == "preempt") { status.preempt = number(value, 0); }
        else if (key == "ext_api") { status.extApi = number(value, -1); }
    }
    if (status.users < 0 || status.usersMax < 0) { return std::nullopt; }
    return status;
}

std::string KiwiSDRClient::statusRefusal(const ServerStatus& status) {
    if (status.offline) { return refusalText("down", ""); }
    if (status.extApi == 0) { return kNoAppsText; }
    if (status.usersMax > 0 && status.users - status.preempt >= status.usersMax) {
        return refusalText("too_busy", std::to_string(status.usersMax));
    }
    return {};
}

void KiwiSDRClient::requireAllowedUrl(const std::string& url) {
    if (isBlockedHost(net::http::urlHost(url))) { throw BlockedHostError(); }
}

int16_t KiwiSDRClient::readBE16(const char* data) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(data);
    const uint16_t value = (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1];
    if (value < 0x8000) {
        return static_cast<int16_t>(value);
    }
    return static_cast<int16_t>(static_cast<int>(value) - 0x10000);
}

bool KiwiSDRClient::parseSndPacket(const std::string& msg, SndPacket& packet, std::vector<dsp::complex_t>& buffer) {
    // "SND", flags, seq (LE32), S-meter (BE16); IQ adds the GPS fields.
    constexpr size_t kRealHeader = 10;
    constexpr size_t kIqHeader = 20;
    if (msg.size() < kRealHeader || msg.compare(0, 3, "SND") != 0) { return false; }
    const auto* b = reinterpret_cast<const uint8_t*>(msg.data());
    packet = SndPacket();
    packet.flags = b[3];
    packet.seq = readLE32(b + 4);
    packet.rssiDbm = 0.1f * (float)(((uint16_t)b[8] << 8) | b[9]) - 127.0f;
    packet.iq = (packet.flags & kFlagIq) != 0;
    packet.newFreq = (packet.flags & kFlagNewFreq) != 0;
    packet.adcOverload = (packet.flags & kFlagAdcOverload) != 0;
    if (packet.flags & kFlagCompressed) { return false; }
    const bool le = (packet.flags & kFlagLittleEndian) != 0;

    if (packet.iq) {
        if (msg.size() < kIqHeader) { return false; }
        packet.lastGpsSolution = b[10];
        packet.gpsSec = readLE32(b + 12);
        packet.gpsNsec = readLE32(b + 16);
        const size_t count = (msg.size() - kIqHeader) / 4;
        buffer.resize(count);
        const uint8_t* s = b + kIqHeader;
        for (size_t k = 0; k < count; k++, s += 4) {
            buffer[k] = dsp::complex_t{ readS16(s, le) / 32767.0f, readS16(s + 2, le) / 32767.0f };
        }
    }
    else {
        const size_t count = (msg.size() - kRealHeader) / 2;
        buffer.resize(count);
        const uint8_t* s = b + kRealHeader;
        for (size_t k = 0; k < count; k++, s += 2) {
            buffer[k] = dsp::complex_t{ readS16(s, le) / 32767.0f, 0.0f };
        }
    }
    packet.samples = buffer.data();
    packet.count = (int)buffer.size();
    return true;
}

std::string KiwiSDRClient::refusalText(const std::string& key, const std::string& value) {
    if (key == "too_busy") {
        // The limit on apps: the Kiwi recognised one after admitting it.
        if (value == "0") { return kNoAppsText; }
        return value.empty() ? "server busy: every channel is in use"
                             : "server busy: all " + value + " channels are in use";
    }
    if (key == "badp") {
        // Codes as the KiwiSDR web UI words them.
        if (value.empty() || value == "0") { return {}; }
        if (value == "1") { return "password required: every channel without a password is in use, or the password is wrong"; }
        if (value == "2") { return "server still determining its local address; try again shortly"; }
        if (value == "3") { return "admin connection not allowed from this address"; }
        if (value == "4") { return "no admin password set; admin only from the local network"; }
        if (value == "5") { return "multiple connections from the same address are not allowed"; }
        if (value == "6") { return "database update in progress; try again in a minute"; }
        if (value == "7") { return "another admin connection is already open"; }
        return "server refused the connection (badp=" + value + ")";
    }
    if (key == "down") { return "server is down"; }
    if (key == "redirect") { return value.empty() ? "server redirects elsewhere" : "server redirects to " + value; }
    if (key == "monitor") { return "server busy: connection parked as a monitor"; }
    if (key == "camp_disconnect") { return "server ended the camping session"; }
    if (key == "ip_limit") {
        // "<minutes>,<address>": the address used up its listening time.
        const std::string minutes = value.substr(0, value.find(','));
        return minutes.empty() ? "time limit for this address reached"
                               : "time limit for this address reached (" + minutes + " min)";
    }
    return {};
}

void KiwiSDRClient::setConnectionStatus(const char* status) {
    std::lock_guard<std::mutex> lock(connectionStatusLock);
    snprintf(connectionStatus, sizeof connectionStatus, "%s", status);
}

std::string KiwiSDRClient::getConnectionStatus() const {
    std::lock_guard<std::mutex> lock(connectionStatusLock);
    if (!refusal.empty()) { return "Refused: " + refusal; }
    return connectionStatus;
}

std::string KiwiSDRClient::refusalReason() const {
    std::lock_guard<std::mutex> lock(connectionStatusLock);
    return refusal;
}

bool KiwiSDRClient::adcOverloadRecent() const {
    const int64_t at = lastOverloadTicks.load();
    if (at == 0) { return false; }
    return Clock::now() - Clock::time_point(Clock::duration(at)) < std::chrono::seconds(1);
}

KiwiSDRClient::~KiwiSDRClient() {
    flog::info("KiwiSDRClient: destructor");
    stop();
}

void KiwiSDRClient::init(const std::string& hostport, bool tls) {
    this->hostPort = hostport;
    useTls = tls;
    setConnectionStatus("Not connected");

    wsClient.beforeConnect = requireAllowedUrl;
    wsClient.onDisconnected = [&]() {
        // Not the end of the session: SND is opened once more.
        if (retrySndAlone) { return; }
        connected = false;
    };

    // kiwiclient's order: authenticate and identify now; answer audio_rate
    // with SET AR OK; go live (AGC, tune, onConnected) once sample_rate says
    // what the stream really runs at. No password is "p=".
    wsClient.onConnected = [&]() {
        wsUpAt = Clock::now();
        anyMessage = false;
        wsClient.sendString("SET auth t=kiwi p=");
        wsClient.sendString("SERVER DE CLIENT sdriak SND");
        wsClient.sendString("SET ident_user=sdriak");
        wsClient.sendString("SET compression=0");
        setConnectionStatus("Connected, waiting for the server...");
    };
    wsClient.onTextMessage = [&](const std::string& msg) {
        flog::info("TEXT: {}", msg);
    };

    wsClient.onBinaryMessage = [&](const std::string& msg) {
        anyMessage = true;
        if (msg.size() <= 3) { return; }
        if (msg.compare(0, 3, "MSG") == 0) {
            parseMsgFrame(msg);
        }
        else if (msg.compare(0, 3, "SND") == 0) {
            using namespace std::chrono_literals;
            auto ctm = Clock::now();
            times.emplace_back(ctm);
            int lastSecondCount = 0;
            for (int q = times.size() - 1; q >= 0; q--) {
                if (times[q] < ctm - 1s) {
                    break;
                }
                lastSecondCount++;
            }
            while (!times.empty() && times.front() < ctm - 2s) {
                times.pop_front();
            }
            char status[100];
            snprintf(status, sizeof status, "Receiving. %d KB/sec (%d)", (lastSecondCount * ((int)msg.size())) / 1024, lastSecondCount);
            setConnectionStatus(status);
            SndPacket packet;
            if (parseSndPacket(msg, packet, sndBuffer)) {
                handlePacket(packet);
            }
        }
    };
    using namespace std::chrono_literals;
    lastPing = Clock::now();
    // Fires on every receive-loop tick, including recv timeouts during a
    // stall — the keepalive must keep flowing even when no data arrives or
    // the server drops the session as inactive. A send failure here throws
    // and tears the session down via the receive loop, which is correct:
    // if the keepalive can't be sent, the connection is gone.
    wsClient.onReceiveLoopTick = [&]() {
        auto now = Clock::now();
        if (now - lastPing > 4s) {
            wsClient.sendString("SET keepalive");
            lastPing = now;
        }
        if (!anyMessage && wsUpAt != Clock::time_point() && now - wsUpAt > kSilenceTimeout) {
            // W/F and SND count as two apps. With a single slot W/F has
            // taken it, and the signal matters more.
            if (!sndAlone && waterfall && waterfall->available()) {
                retrySndAlone = true;
                wsClient.stopSocket();
            }
            else { refuse(kNoAppSlotText); }
            return;
        }
        if (!connected.load() && refusalReason().empty() && wsUpAt != Clock::time_point() && now - wsUpAt > kRateTimeout) {
            flog::warn("KiwiSDRClient: no sample_rate from the server, assuming {} S/s", audioRate());
            if (!audioRateReported) {
                trySend("SET AR OK in=" + std::to_string(audioRate()) + " out=48000");
            }
            goLive();
        }
    };
}

void KiwiSDRClient::handlePacket(SndPacket packet) {
    if (haveSeq) {
        // Forward gaps only (mod 2^32); a repeated or older seq is no loss.
        const uint32_t step = packet.seq - lastSeq;
        if (step > 0 && step < 0x80000000u) {
            seqGapCount += step - 1;
            lastSeq = packet.seq;
        }
    }
    else {
        haveSeq = true;
        lastSeq = packet.seq;
    }
    rssi.store(packet.rssiDbm);
    if (packet.adcOverload) {
        lastOverloadTicks.store(Clock::now().time_since_epoch().count());
    }

    if (packet.iq && packet.count != kKiwiPacketSamples) {
        markCompatible("packets are not 512 samples");
    }
    if (packet.newFreq) {
        newFreqSinceTune = true;
        Flavour expected = Flavour::Unknown;
        serverFlavour.compare_exchange_strong(expected, Flavour::KiwiSDR);
    }
    else if (!newFreqSinceTune.load()) {
        const int64_t sent = tuneSentTicks.load();
        if (sent != 0 && Clock::now() - Clock::time_point(Clock::duration(sent)) > kNewFreqTimeout) {
            newFreqSinceTune = true;
            markCompatible("no NEW_FREQ after a retune");
        }
    }

    // Packets of the other mode arrive while a mode switch takes effect.
    if (packet.iq != (currentModulation.load() == TUNE_IQ)) { return; }
    if (!packet.iq && currentModulation.load() == TUNE_NARROW) {
        handleNarrow(packet);
        return;
    }
    onPacket(packet);
    onSamples(packet.samples, packet.count);
}

// Narrow mode, receive thread: mono packet in, the one before it out as a
// complex window, its gain undone (doc/todo/kiwisdr-narrow-mode.md).
void KiwiSDRClient::handleNarrow(const SndPacket& packet) {
    const double rate = (double)audioRate();
    if (narrowReset.exchange(false) || !monoToIq || monoToIq->sampleRate() != rate) {
        monoToIq = std::make_unique<KiwiMonoToIq>(rate);
        narrowDelay = monoToIq->delay();
        narrowGain = std::make_unique<KiwiNarrowGain>(narrowGainDb.load(), rate);
        narrowHaveHeld = false;
        narrowStepPending = false;
        narrowEffectiveDb = narrowGainDb.load();
    }
    NarrowPacket cur;
    cur.header = packet;
    cur.header.samples = nullptr;
    cur.lsb.resize((size_t)packet.count);
    for (int i = 0; i < packet.count; i++) { cur.lsb[(size_t)i] = packet.samples[i].re * 32767.0f; }
    const double floorLsb = kiwiNoiseFloorLsb(cur.lsb.data(), packet.count, rate);
    cur.floorDb = 20.0 * std::log10(std::max(floorLsb, 1e-3));
    cur.gainDb = narrowEffectiveDb;

    // A requested step lands on a packet boundary; RESTART comes on that
    // packet or the next one. With the held packet and this one, pick the
    // boundary where the noise floor jumped by the step.
    if (narrowStepPending && narrowHaveHeld) {
        narrowStepAge++;
        const bool restart = (packet.flags & kFlagRestart) != 0;
        if (restart || narrowStepAge > kNarrowStepTimeoutPackets) {
            const double expected = narrowStepTo - narrowStepFrom;
            const double atHeld = narrowHeld.floorDb - narrowPrevFloorDb;
            const double atCur = cur.floorDb - narrowHeld.floorDb;
            if (restart && std::fabs(atHeld - expected) < std::fabs(atCur - expected)) { narrowHeld.gainDb = narrowStepTo; }
            cur.gainDb = narrowStepTo;
            narrowEffectiveDb = narrowStepTo;
            narrowStepPending = false;
            narrowGain->stepDone();
        }
    }
    if (narrowHaveHeld) {
        emitNarrow(narrowHeld);
        narrowPrevFloorDb = narrowHeld.floorDb;
    }

    const int want = narrowGain->observe(cur.lsb.data(), packet.count, floorLsb);
    if (want >= 0) {
        flog::info("KiwiSDRClient: narrow gain {} -> {} dB (noise floor {:.1f} LSB)", narrowEffectiveDb, want, floorLsb);
        narrowGainDb = want;
        narrowStepPending = true;
        narrowStepFrom = narrowEffectiveDb;
        narrowStepTo = want;
        narrowStepAge = 0;
        const AgcSettings snap = getAgc();
        trySend(fmt::format("SET agc=0 hang=0 thresh={} slope={} decay={} manGain={}", snap.thresholdDb, snap.slopeDb, snap.decayMs, want));
        trySend("SET reinit");
    }
    narrowHeld = std::move(cur);
    narrowHaveHeld = true;
}

void KiwiSDRClient::emitNarrow(NarrowPacket& p) {
    const int n = (int)p.lsb.size();
    narrowOut.resize((size_t)n);
    // Back to the IQ scale (1/32767 per LSB) at the reference gain.
    const float gain = (float)(std::pow(10.0, (kNarrowReferenceGainDb - p.gainDb) / 20.0) / 32767.0);
    monoToIq->process(p.lsb.data(), n, narrowOut.data(), gain);
    SndPacket out = p.header;
    out.samples = narrowOut.data();
    out.count = n;
    onPacket(out);
    onSamples(out.samples, out.count);
}

void KiwiSDRClient::markCompatible(const char* why) {
    if (serverFlavour.exchange(Flavour::KiwiCompatible) != Flavour::KiwiCompatible) {
        flog::info("KiwiSDRClient: Kiwi-compatible server ({})", why);
    }
}

void KiwiSDRClient::goLive() {
    if (connected.load()) { return; }
    sendAgcLine();
    connected = true;
    setConnectionStatus("Connected, waiting data...");
    if (this->onConnected) {
        onConnected();
    }
}

void KiwiSDRClient::refuse(const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(connectionStatusLock);
        if (!refusal.empty()) { return; }
        refusal = reason;
    }
    flog::warn("KiwiSDRClient: {}: {}", hostPort, reason);
    onError(reason);
    wsClient.stopSocket();
}

void KiwiSDRClient::tune(double freq, Modulation mod) {
    currentFrequency.store(freq);
    const bool switched = currentModulation.exchange(mod) != mod;
    if (switched && mod == TUNE_NARROW) { narrowReset = true; }
    if (connected.load()) {
        if (switched) { sendAgcLine(); }
        sendTuneCommand(freq, mod);
    }
}

void KiwiSDRClient::setNarrowGain(int gainDb) {
    narrowGainDb = std::clamp(gainDb, KiwiNarrowGain::kMinGainDb, KiwiNarrowGain::kMaxGainDb);
    narrowReset = true;
    if (connected.load() && currentModulation.load() == TUNE_NARROW) { sendAgcLine(); }
}

void KiwiSDRClient::setAgc(AgcSettings s) {
    s.thresholdDb  = std::clamp(s.thresholdDb,  -130, 0);
    s.slopeDb      = std::clamp(s.slopeDb,      0, 10);
    s.decayMs      = std::clamp(s.decayMs,      20, 5000);
    s.manualGainDb = std::clamp(s.manualGainDb, 0, 120);
    {
        std::lock_guard<std::mutex> lock(agcMutex);
        agc = s;
    }
    if (connected) {
        sendAgcLine();
    }
}

KiwiSDRClient::AgcSettings KiwiSDRClient::getAgc() const {
    std::lock_guard<std::mutex> lock(agcMutex);
    return agc;
}

bool KiwiSDRClient::trySend(const std::string& cmd) {
    try {
        wsClient.sendString(cmd);
        return true;
    }
    catch (const std::exception& e) {
        flog::warn("KiwiSDRClient: dropped command '{}': {}", cmd, e.what());
        return false;
    }
}

void KiwiSDRClient::sendTuneCommand(double freq, Modulation mod) {
    const double serverFreq = freq - static_cast<double>(serverFrequencyOffset.load());
    // The server clamps the passband to +-(rate/2 - 1); stay just inside.
    const int halfBand = audioRate() / 2 - 100;
    std::string command;
    switch (mod) {
    case Modulation::TUNE_IQ:
        command = fmt::format("SET mod=iq low_cut={} high_cut={} freq={:.3f}", -halfBand, halfBand, serverFreq / 1000.0);
        break;
    case Modulation::TUNE_REAL:
        command = fmt::format("SET mod=usb low_cut=0 high_cut=8000 freq={:.3f}", (serverFreq - 3000) / 1000.0);
        break;
    case Modulation::TUNE_NARROW:
        command = fmt::format("SET mod=usb low_cut={:.0f} high_cut={:.0f} freq={:.3f}", KiwiMonoToIq::kLowCutHz,
                              KiwiMonoToIq::kHighCutHz, (serverFreq - KiwiMonoToIq::kCentreHz) / 1000.0);
        break;
    }
    newFreqSinceTune = false;
    tuneSentTicks.store(Clock::now().time_since_epoch().count());
    wsClient.queueString(std::move(command), "tune");
}

void KiwiSDRClient::sendAgcLine() {
    // Take a snapshot under the mutex so the SET line on the wire
    // always reflects a single, coherent setAgc() — never a mix of
    // before/after values from an in-flight update on another thread.
    AgcSettings snap = getAgc();
    if (currentModulation.load() == TUNE_NARROW) {
        // AGC off at the narrow gain: the output is compensated for it, so the
        // stream keeps one scale (doc/todo/kiwisdr-narrow-mode.md).
        snap.enabled = false;
        snap.hang = false;
        snap.manualGainDb = narrowGainDb.load();
    }
    wsClient.queueString(fmt::format("SET agc={} hang={} thresh={} slope={} decay={} manGain={}",
                                     snap.enabled ? 1 : 0,
                                     snap.hang ? 1 : 0,
                                     snap.thresholdDb,
                                     snap.slopeDb,
                                     snap.decayMs,
                                     snap.manualGainDb),
                         "agc");
}

void KiwiSDRClient::parseMsgFrame(const std::string& msg) {
    std::istringstream iss(msg);
    std::string token;
    iss >> token;  // consume the "MSG" prefix
    while (iss >> token) {
        const auto eq = token.find('=');
        if (eq == std::string::npos) {
            onKeyValue(token, std::string());
            continue;
        }
        onKeyValue(token.substr(0, eq), url::decode(token.substr(eq + 1)));
    }
}

void KiwiSDRClient::onKeyValue(const std::string& key, const std::string& value) {
    auto it = keyValues.find(key);
    if (it != keyValues.end() && it->second == value) {
        return;
    }
    keyValues[key] = value;
    const std::string refused = refusalText(key, value);
    if (!refused.empty()) {
        refuse(refused);
        return;
    }
    if (key == "audio_rate") {
        const int rate = (int)std::lround(parseDouble(value));
        if (rate > 0) {
            const bool changed = audioRateHz.exchange(rate) != rate;
            audioRateReported = true;
            trySend("SET AR OK in=" + std::to_string(rate) + " out=48000");
            // Some Kiwis report sample_rate first. The session is then live
            // and tuned with a passband for the rate assumed until now.
            const double last = currentFrequency.load();
            if (changed && last != 0.0 && connected.load()) {
                sendTuneCommand(last, currentModulation.load());
            }
        }
    }
    else if (key == "sample_rate") {
        const double rate = parseDouble(value);
        if (rate > 0.0) {
            sampleRateHz.store(rate);
            flog::info("KiwiSDRClient: {}: audio_rate {}, sample_rate {}", hostPort, audioRate(), std::to_string(rate));
            // An exact rate does not tell the flavour: Web-888 firmware
            // reports one too and still sends NEW_FREQ. The packets decide.
            goLive();
        }
    }
    else if (key == "freq_offset") {
        serverFrequencyOffset.store(parseKhzToHz(value));
        // Re-issue the last user-requested tune so the displayed
        // frequency stays correct once the offset is known. Skip if
        // no tune has happened yet (currentFrequency still default).
        const double last = currentFrequency.load();
        if (last != 0.0 && connected.load()) {
            sendTuneCommand(last, currentModulation.load());
        }
    }
    else if (key == "bandwidth") {
        // Reported in Hz (e.g. "30000000", or "32000000" on wideband Kiwis).
        const double hz = parseDouble(value);
        if (hz > 0.0) {
            serverBandwidth.store(static_cast<int64_t>(std::llround(hz)));
        }
    }
}

std::optional<KiwiSDRClient::ServedRange> KiwiSDRClient::getServedRange() const {
    const int64_t bw = serverBandwidth.load();
    if (bw <= 0) {
        return std::nullopt;
    }
    const int64_t foff = serverFrequencyOffset.load();
    return ServedRange{ foff, foff + bw };
}

int64_t KiwiSDRClient::parseKhzToHz(const std::string& value) {
    // KiwiSDR reports frequencies in kHz with up to 3 decimal places
    // (1 Hz precision). Use the classic locale to avoid surprises with
    // comma-as-decimal locales.
    std::istringstream iss(value);
    iss.imbue(std::locale::classic());
    double khz = 0.0;
    iss >> khz;
    if (!iss) return 0;
    return static_cast<int64_t>(std::llround(khz * 1000.0));
}

// /VER doubles as the scheme probe. A Kiwi behind TLS answers http:// with a
// redirect (hra.remoteqth.com: 302 to its https site root), so the request
// follows redirects and origin becomes the final URL's scheme://host[:port];
// when the redirect lands somewhere other than /VER, /VER is asked again on
// that origin. origin stays http://host:port when the probe fails, and the
// websocket then follows the redirect itself.
uint64_t KiwiSDRClient::fetchServerTimestamp(std::string& origin) {
    using namespace std::chrono;
    const uint64_t fallback = static_cast<uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
    try {
        net::http::CurlRequestOptions options;
        options.connectTimeoutMs = 5000;
        options.timeoutMs = 5000;
        options.maxRedirects = 5;
        // A redirect to the site root brings the web page along.
        options.maxBody = 1024 * 1024;
        options.headers["Accept"] = "application/json, text/plain, */*";
        options.shouldCancel = [this] { return !running.load(); };

        auto response = getChecked(origin + "/VER", options);
        const std::string finalOrigin = net::http::urlOrigin(response.effectiveUrl);
        if (!finalOrigin.empty()) {
            origin = finalOrigin;
        }
        if (net::http::urlPath(response.effectiveUrl) != "/VER") {
            flog::info("KiwiSDRClient: /VER moved to {}, asking {}/VER", response.effectiveUrl, origin);
            response = getChecked(origin + "/VER", options);
        }
        const std::string resolved = net::http::urlOrigin(response.effectiveUrl);
        if (!resolved.empty()) { origin = resolved; }
        const int status = static_cast<int>(response.status);
        if (status != 200) {
            throw std::runtime_error("KiwiSDRClient: /VER HTTP status " + std::to_string(status));
        }

        auto j = nlohmann::json::parse(response.body, nullptr, /*allow_exceptions=*/false);
        if (!j.is_discarded() && j.contains("ts")) {
            const auto& ts = j["ts"];
            if (ts.is_number_unsigned()) {
                return ts.get<uint64_t>();
            }
            if (ts.is_string()) {
                try { return std::stoull(ts.get<std::string>()); } catch (...) {}
            }
        }
        throw std::runtime_error("KiwiSDRClient: /VER JSON missing ts");
    }
    catch (const BlockedHostError&) {
        throw;
    }
    catch (const std::exception& e) {
        flog::warn("KiwiSDRClient: /VER fetch failed, using local timestamp fallback: {}", e.what());
    }
    catch (...) {
        flog::warn("KiwiSDRClient: /VER fetch failed, using local timestamp fallback: unknown");
    }
    return fallback;
}

std::optional<KiwiSDRClient::ServerStatus> KiwiSDRClient::checkServerStatus(const std::string& origin) {
    if (isLocalAddress(net::http::urlHost(origin))) { return std::nullopt; }
    std::optional<ServerStatus> status;
    try {
        net::http::CurlRequestOptions options;
        options.connectTimeoutMs = 3000;
        options.timeoutMs = 3000;
        options.maxRedirects = 3;
        options.maxBody = 64 * 1024;
        options.shouldCancel = [this] { return !running.load(); };
        const auto response = getChecked(origin + "/status", options);
        // Its websockets would answer the same: a blocked address, or a web
        // server in front that keeps apps out.
        if (response.status == 403) { throw RefusedError(kForbiddenText); }
        if (response.status == 200) { status = parseStatus(response.body); }
    }
    catch (const RefusedError&) {
        throw;
    }
    catch (const std::exception& e) {
        flog::info("KiwiSDRClient: {}: no /status ({})", hostPort, e.what());
    }
    if (!status) { return std::nullopt; }
    const std::string reason = statusRefusal(*status);
    if (!reason.empty()) { throw RefusedError(reason); }
    return status;
}

void KiwiSDRClient::resetSessionState() {
    keyValues.clear();
    times.clear();
    serverFrequencyOffset.store(0);
    serverBandwidth.store(0);
    sampleRateHz.store(0.0);
    serverFlavour.store(Flavour::Unknown);
    rssi.store(-127.0f);
    seqGapCount.store(0);
    lastOverloadTicks.store(0);
    audioRateReported = false;
    haveSeq = false;
    lastSeq = 0;
    wsUpAt = Clock::time_point();
    anyMessage = false;
    sndAlone = false;
    retrySndAlone = false;
    tuneSentTicks.store(0);
    newFreqSinceTune = true;
    std::lock_guard<std::mutex> lock(connectionStatusLock);
    refusal.clear();
}

bool KiwiSDRClient::requestStop() {
    const bool wasRunning = running.exchange(false);
    wsClient.stopSocket();
    return wasRunning;
}

void KiwiSDRClient::stop() {
    const bool wasRunning = requestStop();
    if (waterfall) { waterfall->stop(); }
    if (looperThread.joinable()) {
        if (looperThread.get_id() != std::this_thread::get_id()) {
            looperThread.join();
        }
    }
    connected = false;
    if (wasRunning && refusalReason().empty()) { setConnectionStatus("Disconnected"); }
}

void KiwiSDRClient::start() {
    if (running.load()) { return; }
    if (looperThread.joinable()) {
        looperThread.join();
    }
    setConnectionStatus("Connecting..");
    resetSessionState();
    running = true;
    connected = false;
    wsClient.reset();
    looperThread = std::thread([this]() {
        flog::info("calling x.connectAndReceiveLoop..");
        try {
            auto parsed = url::splitHostPort(hostPort);
            if (!parsed) {
                throw std::runtime_error("KiwiSDRClient: malformed host:port: " + hostPort);
            }
            const bool bracket = parsed->host.find(':') != std::string::npos && parsed->host.front() != '[';
            const std::string host = bracket ? "[" + parsed->host + "]" : parsed->host;
            std::string origin = (useTls ? "https://" : "http://") + host + ":" + std::to_string(parsed->port);
            const uint64_t ts = fetchServerTimestamp(origin);
            if (!running.load()) { return; }
            const auto status = checkServerStatus(origin);
            if (!running.load()) { return; }
            const std::string tsPath = std::to_string(ts);
            const bool oneConnection = status && status->extApi == 1;
            if (waterfall && oneConnection) { waterfall->stop(kOneConnectionText); }
            if (waterfall && !oneConnection) {
                // W/F first: it claims a waterfall-capable channel, which
                // the SND connection with the same ts then joins.
                const auto cancel = [this] { return !running.load(); };
                waterfall->start(origin + "/" + tsPath + "/W/F", waterfallSpeed, 0, waterfallCfKhz);
                if (!waterfall->waitReady(kWaterfallSetupTimeout, cancel)) {
                    flog::warn("KiwiSDRClient: {}: no server waterfall ({}), audio only",
                               hostPort, waterfall->unavailableReason());
                    waterfall->stop();
                }
            }
            // origin is http(s)://host[:port]; WSClient maps it to ws(s).
            wsClient.connectAndReceiveLoop(origin + "/" + tsPath + "/SND");
            if (retrySndAlone) {
                flog::warn("KiwiSDRClient: {}: no answer while the waterfall is connected, trying without it", hostPort);
                waterfall->stop(kOneConnectionText);
                const auto until = Clock::now() + kSlotReleaseDelay;
                while (running.load() && Clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
                // A new ts: the old one may still belong to the W/F connection.
                const uint64_t sndTs = running.load() ? fetchServerTimestamp(origin) : 0;
                sndAlone = true;
                retrySndAlone = false;
                wsUpAt = Clock::time_point();
                // reset() before reading running: a stop() that comes later
                // still finds its stopSocket() in effect.
                wsClient.reset();
                if (running.load()) { wsClient.connectAndReceiveLoop(origin + "/" + std::to_string(sndTs) + "/SND"); }
                else { wsClient.stopSocket(); }
            }
            if (waterfall) { waterfall->stop(); }
            flog::info("x.connectAndReceiveLoop exited.");
            connected = false;
            if (running.exchange(false)) {
                const std::string refused = refusalReason();
                setConnectionStatus(refused.empty() ? "Disconnected by the server" : refused.c_str());
                onDisconnected();
            }
        }
        catch (const RefusedError& e) {
            if (waterfall) { waterfall->stop(); }
            connected = false;
            refuse(e.what());
            if (running.exchange(false)) { onDisconnected(); }
        }
        catch (const std::exception& e) {
            flog::error("KiwiSDRClient: Exception: {}", e.what());
            if (waterfall) { waterfall->stop(); }
            char status[100];
            snprintf(status, sizeof status, "Error: %s", e.what());
            setConnectionStatus(status);
            connected = false;
            if (running.exchange(false)) { onError(e.what()); }
        }
        catch (...) {
            // Anything escaping this thread calls std::terminate and kills
            // the whole app — swallow and report instead.
            flog::error("KiwiSDRClient: unknown exception in network thread");
            if (waterfall) { waterfall->stop(); }
            setConnectionStatus("Error: unknown exception");
            connected = false;
            if (running.exchange(false)) { onError("unknown exception"); }
        }
    });
}
