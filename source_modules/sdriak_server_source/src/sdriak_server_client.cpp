#include "sdriak_server_client.h"
#include <volk/volk.h>
#include <algorithm>
#include <cstring>
#include <cmath>
#include <utils/flog.h>
#include <utils/proxy_socket.h>
#include <utils/proto/pbkdf2_sha256.h>

using namespace std::chrono_literals;

namespace {
    constexpr int SAMPLE_STREAM_HEADER_SIZE = 8;
    // Sized by the wire limit, not the local STREAM_BUFFER_SIZE, so a desktop
    // server's full-size blocks are accepted by a 32-bit Android client. The
    // decompressor splits each one to its output stream's capacity.
    constexpr int DECOMP_INPUT_BUFFER_SIZE = SERVER_PROTOCOL_MAX_BLOCK * sizeof(dsp::complex_t) + SAMPLE_STREAM_HEADER_SIZE;
    // Dead-link watchdog for heartbeat-capable servers, which send traffic at
    // least every 5 s. Mirrors the server's own HEARTBEAT_TIMEOUT.
    constexpr int LINK_TIMEOUT_MS = 15000;

    std::string incompatibleServerMessage(const server::HelloPayload* peer = nullptr) {
        std::string message = "Incompatible SDRIAK server. ";
        if (peer) {
            message += "The server reports protocol " + std::to_string(peer->protocolMajor) +
                       "." + std::to_string(peer->protocolMinor) + ". ";
        }
        return message + "This client requires protocol " + std::to_string(server::SERVER_PROTOCOL_MAJOR) +
               ". Update the client and server to matching SDRIAK builds.";
    }
}

namespace server {
    Client::Client(std::shared_ptr<net::Socket> sock, dsp::stream<dsp::complex_t>* out, const std::string& password, const std::atomic<bool>* cancellation) {
        AuthKey authKey{};
        AuthKey* authKeyPtr = nullptr;
        if (!password.empty()) {
            deriveAuthKey(password, authKey);
            authKeyPtr = &authKey;
        }

        try {
            init(sock, out, authKeyPtr, cancellation);
        }
        catch (...) {
            std::fill(authKey.begin(), authKey.end(), 0);
            throw;
        }
        std::fill(authKey.begin(), authKey.end(), 0);
    }

    Client::Client(std::shared_ptr<net::Socket> sock, dsp::stream<dsp::complex_t>* out, const AuthKey& authKey, const std::atomic<bool>* cancellation) {
        init(sock, out, &authKey, cancellation);
    }

    void deriveAuthKey(const std::string& password, AuthKey& authKey) {
        crypto::pbkdf2Sha256((const uint8_t*)password.data(), password.size(),
            (const uint8_t*)SERVER_AUTH_SALT, sizeof(SERVER_AUTH_SALT) - 1,
            SERVER_AUTH_PBKDF2_ITERATIONS, authKey.data(), authKey.size());
    }

    void Client::init(std::shared_ptr<net::Socket> sock, dsp::stream<dsp::complex_t>* out, const AuthKey* authKey, const std::atomic<bool>* cancellation) {
        this->sock = sock;
        output = out;
        if (cancellation && cancellation->load()) {
            throw std::runtime_error("Connection cancelled");
        }

        // Allocate buffers
        rbuffer = std::make_unique<uint8_t[]>(SERVER_MAX_PACKET_SIZE);
        sbuffer = std::make_unique<uint8_t[]>(SERVER_MAX_PACKET_SIZE);

        // Initialize headers
        r_pkt_hdr = reinterpret_cast<PacketHeader*>(rbuffer.get());
        r_pkt_data = rbuffer.get() + sizeof(PacketHeader);
        r_cmd_hdr = (CommandHeader*)r_pkt_data;
        r_cmd_data = rbuffer.get() + sizeof(PacketHeader) + sizeof(CommandHeader);

        s_pkt_hdr = reinterpret_cast<PacketHeader*>(sbuffer.get());
        s_pkt_data = sbuffer.get() + sizeof(PacketHeader);
        s_cmd_hdr = (CommandHeader*)s_pkt_data;
        s_cmd_data = sbuffer.get() + sizeof(PacketHeader) + sizeof(CommandHeader);

        // Initialize decompressor
        dctx.reset(ZSTD_createDCtx());
        if (!dctx) {
            throw std::runtime_error("Failed to create ZSTD decompressor context");
        }

        // Initialize DSP
        decompIn.setBufferSize(DECOMP_INPUT_BUFFER_SIZE);
        decompIn.clearWriteStop();
        decomp.init(&decompIn);
        chain.init(&decomp.out, output);
        chain.setSampleRate(receivedState.sampleRate);
        chain.setPrebufferMsec(rxPrebufferMsec, false, false);
        decomp.start();
        chain.start();

        // Start worker thread
        workerThread = std::thread(&Client::worker, this);

        int res;
        try {
            res = hello(authKey, cancellation);
            if (res == 0) { res = getUI(cancellation); }
        }
        catch (...) {
            close();
            throw;
        }
        if (res < 0) {
            // Close client
            close();

            // Throw error
            switch (res) {
            case CONN_ERR_TIMEOUT:
                throw std::runtime_error("Timed out");
            case CONN_ERR_BUSY:
                throw std::runtime_error("Server busy");
            case CONN_ERR_PROTOCOL:
                throw std::runtime_error("Could not read the SDRIAK server handshake");
            case CONN_ERR_INVALID_MENU:
                throw std::runtime_error(unreadableSourceMenu);
            case CONN_ERR_AUTH:
                throw std::runtime_error("Authentication failed");
            case CONN_ERR_CANCELLED:
                throw std::runtime_error("Connection cancelled");
            default:
                throw std::runtime_error("Unknown error");
            }
        }
    }

    Client::~Client() {
        close();
    }

    static int menuSource(const SmGui::DrawList& menu) {
        const auto& elements = menu.elements;
        for (size_t i = 0; i + 2 < elements.size(); ++i) {
            if (elements[i].type == SmGui::DRAW_LIST_ELEM_TYPE_DRAW_STEP && elements[i].step == SmGui::DRAW_STEP_COMBO &&
                elements[i + 1].str == SERVER_SOURCE_SELECTOR_ID) {
                return elements[i + 2].i;
            }
        }
        return -1;
    }

    std::optional<Client::MenuAction> Client::drawMenu(bool waitingForSync, bool sourceSelectionLocked, bool startupLocked) {
        MenuAction action{};
        if (!waitingForSync) { pendingMenu.tryTake(displayedMenu); }
        displayedMenu.draw(action.id, action.value, action.syncRequired, waitingForSync, &action.event,
                           sourceSelectionLocked ? SERVER_SOURCE_SELECTOR_ID : nullptr, startupEdits, startupLocked);
        if (action.id.empty()) { return std::nullopt; }
        if (displayedMenu.startupActionPrerequisites(action.id)) {
            action.startupAction = true;
            action.startupSource = menuSource(displayedMenu);
        }
        return action;
    }

    void Client::rejectStartupEdit(const MenuAction& action) {
        if (action.startupSource == menuSource(displayedMenu)) {
            startupEdits.markRejected(action.id, action.value, action.rejection);
        }
    }

    std::string Client::collectStartupEdits(std::vector<MenuAction>& actions, bool readyOnly, const MenuAction* pendingAction) {
        if (!pendingAction && startupEdits.empty()) { return {}; }
        pendingMenu.tryTake(displayedMenu);
        const int source = menuSource(displayedMenu);
        const std::vector<std::string>* prerequisites = nullptr;
        if (pendingAction) {
            prerequisites = displayedMenu.startupActionPrerequisites(pendingAction->id);
            if (!prerequisites || pendingAction->startupSource != source) {
                return "Connect is no longer available. Review the current source settings.";
            }
        }
        std::vector<SmGui::StartupChange> changes;
        if (auto error = startupEdits.collect(displayedMenu, changes, readyOnly, prerequisites); !error.empty()) { return error; }
        for (auto& change : changes) {
            const bool typed = displayedMenu.isTypedStartupControl(change.id);
            actions.push_back({std::move(change.id), std::move(change.value), true, false, source, 0, typed, {}});
        }
        return {};
    }

    std::shared_ptr<PacketWaiter> Client::sendMenuAction(MenuAction action) {
        SmGui::DrawListElem id{};
        id.type = SmGui::DRAW_LIST_ELEM_TYPE_STRING;
        id.str = std::move(action.id);
        std::lock_guard lock(sendMtx);
        constexpr int capacity = SERVER_MAX_PACKET_SIZE - sizeof(PacketHeader) - sizeof(CommandHeader);
        auto command = COMMAND_UI_ACTION;
        int offset = 1;
        if (action.startupAction || action.typedStartup) {
            command = action.startupAction ? COMMAND_RUN_STARTUP_ACTION : COMMAND_SET_STARTUP_CONTROL;
            const int32_t source = action.startupSource.value();
            memcpy(s_cmd_data, &source, sizeof source);
            offset = sizeof source;
        }
        else { s_cmd_data[0] = action.syncRequired; }
        const int idSize = SmGui::DrawList::storeItem(id, s_cmd_data + offset, capacity - offset);
        if (idSize < 0) { throw std::runtime_error("Could not encode remote menu action"); }
        int valueSize = 0;
        if (!action.startupAction) {
            valueSize = SmGui::DrawList::storeItem(action.value, s_cmd_data + offset + idSize, capacity - offset - idSize);
            if (valueSize < 0) { throw std::runtime_error("Could not encode remote menu value"); }
        }
        auto waiter = action.syncRequired ? awaitCommandAck(command) : nullptr;
        if (sendCommandLocked(command, offset + idSize + valueSize)) { return waiter; }
        if (waiter) { forgetCommandAck(waiter); }
        return nullptr;
    }

    std::shared_ptr<PacketWaiter> Client::requestMenu() {
        auto waiter = awaitCommandAck(COMMAND_GET_UI);
        if (sendCommand(COMMAND_GET_UI, 0)) { return waiter; }
        forgetCommandAck(waiter);
        return nullptr;
    }

    bool Client::applyMenu(const std::vector<uint8_t>& payload, MenuAction* startup, bool* accepted) {
        if (payload.empty()) { return false; }
        int offset = 0;
        if (startup && (startup->typedStartup || startup->startupAction)) {
            SmGui::DrawListElem result{};
            offset = SmGui::DrawList::loadItem(result, payload.data(), static_cast<int>(payload.size()));
            if (offset <= 0 || result.type != SmGui::DRAW_LIST_ELEM_TYPE_STRING || result.str.size() > SERVER_SOURCE_ERROR_MAX_BYTES) {
                return false;
            }
            startup->rejection = std::move(result.str);
        }
        SmGui::DrawList updated;
        if (updated.load(payload.data() + offset, static_cast<int>(payload.size()) - offset) < 0) { return false; }
        const auto& elements = updated.elements;
        menuControls.clear();
        for (size_t i = 0; i + 1 < elements.size(); ++i) {
            if (elements[i].type != SmGui::DRAW_LIST_ELEM_TYPE_DRAW_STEP) { continue; }
            switch (elements[i].step) {
            case SmGui::DRAW_STEP_COMBO:
            case SmGui::DRAW_STEP_BUTTON:
            case SmGui::DRAW_STEP_RADIO_BUTTON:
            case SmGui::DRAW_STEP_SLIDER_INT:
            case SmGui::DRAW_STEP_SLIDER_FLOAT_WITH_STEPS:
            case SmGui::DRAW_STEP_INPUT_INT:
            case SmGui::DRAW_STEP_BOUNDED_STARTUP_INT:
            case SmGui::DRAW_STEP_STARTUP_CONTROL:
            case SmGui::DRAW_STEP_STARTUP_ACTION:
            case SmGui::DRAW_STEP_CHECKBOX:
            case SmGui::DRAW_STEP_SLIDER_FLOAT:
            case SmGui::DRAW_STEP_INPUT_TEXT:
            case SmGui::DRAW_STEP_INPUT_FLOAT:
            case SmGui::DRAW_STEP_INPUT_DOUBLE:
                menuControls.insert(elements[i + 1].str);
                break;
            default:
                break;
            }
        }
        const int source = menuSource(updated);
        if (source >= 0) { selectedRemoteSource = source; }
        if (startup && accepted) {
            const auto* value = updated.startupValue(startup->id);
            *accepted = false;
            if (startup->startupAction) {
                *accepted = startup->startupSource == source && startup->rejection.empty();
            }
            else if (startup->startupSource == source && value && value->type == startup->value.type) {
                if (startup->typedStartup) { *accepted = startup->rejection.empty() && updated.isTypedStartupControl(startup->id); }
                else {
                    switch (value->type) {
                    case SmGui::DRAW_LIST_ELEM_TYPE_INT: *accepted = value->i == startup->value.i; break;
                    case SmGui::DRAW_LIST_ELEM_TYPE_BOOL: *accepted = value->b == startup->value.b; break;
                    case SmGui::DRAW_LIST_ELEM_TYPE_STRING: *accepted = value->str == startup->value.str; break;
                    default: break;
                    }
                }
            }
        }
        pendingMenu.publish(std::move(updated));
        return true;
    }

    std::shared_ptr<PacketWaiter> Client::sendFrequency(double freq) {
        if (!isOpen()) { return nullptr; }
        auto waiter = awaitCommandAck(COMMAND_SET_FREQUENCY);
        std::lock_guard lock(sendMtx);
        memcpy(s_cmd_data, &freq, sizeof(freq));
        if (sendCommandLocked(COMMAND_SET_FREQUENCY, sizeof(freq))) { return waiter; }
        forgetCommandAck(waiter);
        return nullptr;
    }

    void Client::applyRxPrebufferModeLocked(bool resetBuffer) {
        // The chain runs from the constructor until close(), so the mode
        // switch is always live here.
        chain.setPrebufferMsec(rxPrebufferMsec, resetBuffer, true);
    }

    void Client::setSampleType(dsp::compression::PCMType type) {
        if (!isOpen()) { return; }
        std::lock_guard lck(sendMtx);
        s_cmd_data[0] = type;
        sendCommandLocked(COMMAND_SET_SAMPLE_TYPE, 1);
    }

    void Client::setCompression(bool enabled) {
        if (!isOpen()) { return; }
        std::lock_guard lck(sendMtx);
        s_cmd_data[0] = enabled;
        sendCommandLocked(COMMAND_SET_COMPRESSION, 1);
    }

    void Client::setRxPrebufferMsec(int msec) {
        std::lock_guard lck(bufferMtx);
        rxPrebufferMsec = std::clamp(msec, 0, MAX_RX_PREBUFFER_MSEC);
        applyRxPrebufferModeLocked(true);
    }

    int Client::getRxPrebufferPercent() {
        // -1 when the prebuffer is bypassed (no buffer to fill).
        return chain.getPercentFull();
    }

    void Client::prepareStream() {
        std::lock_guard lock(bufferMtx);
        applyRxPrebufferModeLocked(true);
    }

    bool Client::startStream(uint64_t playbackId) {
        std::lock_guard lock(sendMtx);
        acceptingIqFor = playbackId;
        int size = 0;
        if (recoverableSourceErrors) {
            memcpy(s_cmd_data, &playbackId, sizeof(playbackId));
            size = sizeof(playbackId);
        }
        if (sendCommandLocked(COMMAND_START, size)) { return true; }
        acceptingIqFor = 0;
        return false;
    }

    void Client::stopStream() {
        stopAcceptingIq();
        sendCommand(COMMAND_STOP, 0);
    }

    void Client::close() {
        // Stop worker
        stopAcceptingIq();
        decompIn.stopWriter();
        if (sock) { sock->close(); }
        if (workerThread.joinable()) { workerThread.join(); }
        decompIn.clearWriteStop();

        // Stop DSP
        chain.stop();
        decomp.stop();
    }

    bool Client::isOpen() {
        return sock && sock->isOpen();
    }

    void Client::stopAcceptingIq() {
        {
            std::lock_guard lock(bufferMtx);
            acceptingIqFor = 0;
        }
        sampleRateApplied.notify_all();
    }

    void Client::setReceiveSampleRate(double rate) {
        {
            std::lock_guard lock(bufferMtx);
            // The socket reader owns this transition and cannot feed the
            // decoder while we discard its old-rate input and prebuffer.
            decomp.stop();
            chain.stop();
            decompIn.flush();
            chain.discardUnreadInput();
            chain.setSampleRate(rate);
            decomp.start();
            chain.start();
        }
        receivedState.sampleRate = rate;
        ++receivedState.rateRevision;
        pendingState.publish(receivedState);
    }

    void Client::acknowledgeSampleRate(uint64_t revision) {
        if (appliedRateRevision.load() >= revision) { return; }
        {
            std::lock_guard lock(bufferMtx);
            appliedRateRevision = std::max(appliedRateRevision.load(), revision);
        }
        sampleRateApplied.notify_all();
    }

    bool Client::publishIq(size_t size, uint64_t playbackId) {
        uint16_t sampleType;
        memcpy(&sampleType, decompIn.writeBuf + 2, sizeof(sampleType));
        const int width = dsp::compression::SampleStreamDecompressor::bytesPerSample(sampleType);
        if (!width || size - SAMPLE_STREAM_HEADER_SIZE < size_t(width)) { return true; }
        const auto revision = receivedState.rateRevision;
        if (appliedRateRevision.load() < revision) {
            // Hold the first new-rate block in the decoder's write buffer.
            // Stop and disconnect also release this wait.
            std::unique_lock lock(bufferMtx);
            sampleRateApplied.wait(lock, [&] {
                return appliedRateRevision.load() >= revision || acceptingIqFor.load() != playbackId;
            });
        }
        if (acceptingIqFor.load() != playbackId) { return true; }
        if (!decompIn.swap(static_cast<int>(size))) { return false; }
        ++receivedIq;
        return true;
    }

    void Client::worker() {
        while (true) {
            // A handshaken heartbeat-capable server sends traffic at least
            // every heartbeat interval, so bound the wait and treat a long
            // silence as a dead link (silent network drop, issue #1462).
            // Other servers are legitimately silent while stopped: wait
            // forever and rely on close() waking the recv via shutdown().
            bool watchdog = protocolReady.load() && serverHeartbeat.load();

            // Receive header
            int rres = sock->recv(rbuffer.get(), sizeof(PacketHeader), true, watchdog ? LINK_TIMEOUT_MS : net::NO_TIMEOUT);
            if (rres <= 0) {
                // recv() only returns 0 with the socket still open on a
                // timeout; on close/error it closes the socket first.
                if (rres == 0 && watchdog && sock->isOpen()) {
                    flog::error("SDRIAK server link timed out (no traffic for {0} ms), disconnecting", LINK_TIMEOUT_MS);
                }
                break;
            }

            // Validate the server-supplied size before using it as a receive
            // length: rbuffer is a fixed SERVER_MAX_PACKET_SIZE allocation, so
            // an out-of-range size would overflow it (and a value below the
            // header size would wrap the unsigned subtraction below).
            if (r_pkt_hdr->size < sizeof(PacketHeader) || r_pkt_hdr->size > SERVER_MAX_PACKET_SIZE) {
                flog::error("Invalid packet size from server: {0}", r_pkt_hdr->size);
                break;
            }

            // Receive remaining data
            if (sock->recv(&rbuffer[sizeof(PacketHeader)], r_pkt_hdr->size - sizeof(PacketHeader), true, PROTOCOL_TIMEOUT_MS) <= 0) {
                break;
            }

            // Increment data counter
            bytes += r_pkt_hdr->size;
            const size_t payloadSize = (size_t)r_pkt_hdr->size - sizeof(PacketHeader);

            // The receiver merges the server's fields into a complete
            // record. The selected source owner applies the published state.
            if (r_pkt_hdr->type == PACKET_TYPE_COMMAND) {
                if (r_pkt_hdr->size < sizeof(PacketHeader) + sizeof(CommandHeader)) {
                    flog::error("Invalid command packet size from server: {0}", r_pkt_hdr->size);
                    break;
                }

                // TODO: Move to command handler
                if (r_cmd_hdr->cmd == COMMAND_SET_SAMPLERATE && r_pkt_hdr->size == sizeof(PacketHeader) + sizeof(CommandHeader) + sizeof(double)) {
                    // memcpy: r_cmd_data is not 8-byte aligned (header offsets).
                    double samplerate;
                    memcpy(&samplerate, r_cmd_data, sizeof(double));
                    // Don't trust the server: the prebuffer sizes its ring
                    // from samplerate x prebuffer duration, so NaN, infinity
                    // or an enormous rate would become an undefined
                    // float-to-size_t conversion or a huge allocation that
                    // throws out of this thread. With the duration capped at
                    // MAX_RX_PREBUFFER_MSEC, bounding the rate bounds the ring.
                    if (!std::isfinite(samplerate) || samplerate <= 0.0 || samplerate > MAX_SERVER_SAMPLERATE) {
                        flog::error("Ignoring invalid samplerate from server: {0}", samplerate);
                    }
                    else if (receivedState.sampleRate != samplerate) {
                        try {
                            setReceiveSampleRate(samplerate);
                        }
                        catch (const std::exception& e) {
                            flog::error("Could not apply SDRIAK server sample rate: {}", e.what());
                            break;
                        }
                    }
                }
                else if (r_cmd_hdr->cmd == COMMAND_SET_TUNING_LIMITS && r_pkt_hdr->size == sizeof(PacketHeader) + sizeof(CommandHeader) + 1 + 2 * sizeof(double)) {
                    bool enabled = r_cmd_data[0];
                    double limitMin, limitMax;
                    memcpy(&limitMin, &r_cmd_data[1], sizeof(double));
                    memcpy(&limitMax, &r_cmd_data[1 + sizeof(double)], sizeof(double));
                    // Don't trust the server: non-finite or inverted limits
                    // would become garbage (uint64_t) casts in the frequency
                    // selector and could lock the user out of tuning.
                    if (enabled && (!std::isfinite(limitMin) || !std::isfinite(limitMax) || limitMin > limitMax)) {
                        flog::error("Ignoring invalid tuning limits from server: [{0}, {1}]", limitMin, limitMax);
                    }
                    else {
                        const auto limits = enabled ? std::optional<TuningLimits>{{limitMin, limitMax}} : std::nullopt;
                        if (!(receivedState.limits == limits)) {
                            receivedState.limits = limits;
                            pendingState.publish(receivedState);
                        }
                    }
                }
                else if (r_cmd_hdr->cmd == COMMAND_UI_INVALIDATED && payloadSize == sizeof(CommandHeader)) {
                    menuInvalidated = true;
                }
                else if (r_cmd_hdr->cmd == COMMAND_DISCONNECT) {
                    flog::error("Asked to disconnect by the server");
                    serverBusy = true;
                    cancelAllWaiters();
                }
                else if (r_cmd_hdr->cmd == COMMAND_AUTH_CHALLENGE && r_pkt_hdr->size == sizeof(PacketHeader) + sizeof(CommandHeader) + SERVER_AUTH_CHALLENGE_SIZE) {
                    {
                        std::lock_guard lck(authMtx);
                        memcpy(authChallenge.data(), r_cmd_data, authChallenge.size());
                        authChallengeReady = true;
                    }
                    authCnd.notify_all();
                }
                else if (r_cmd_hdr->cmd == COMMAND_HEARTBEAT && r_pkt_hdr->size == sizeof(PacketHeader) + sizeof(CommandHeader) + sizeof(uint32_t)) {
                    std::lock_guard lck(sendMtx);
                    memcpy(s_cmd_data, r_cmd_data, sizeof(uint32_t));
                    sendCommandAckLocked(COMMAND_HEARTBEAT, sizeof(uint32_t));
                }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_COMMAND_ACK) {
                if (r_pkt_hdr->size < sizeof(PacketHeader) + sizeof(CommandHeader)) {
                    flog::error("Invalid command ACK packet size from server: {0}", r_pkt_hdr->size);
                    break;
                }

                // Copy the payload into the matching waiters and wake them.
                int payloadSize = (int)r_pkt_hdr->size - (int)(sizeof(PacketHeader) + sizeof(CommandHeader));
                if (payloadSize < 0) { payloadSize = 0; }
                std::lock_guard lck(waitersMtx);
                for (auto it = commandAckWaiters.begin(); it != commandAckWaiters.end();) {
                    if (it->second == r_cmd_hdr->cmd) {
                        it->first->notify(r_cmd_data, payloadSize);
                        it = commandAckWaiters.erase(it);
                    }
                    else {
                        ++it;
                    }
                }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_BASEBAND) {
                if (payloadSize < SAMPLE_STREAM_HEADER_SIZE || payloadSize > (size_t)DECOMP_INPUT_BUFFER_SIZE) {
                    flog::error("Invalid baseband packet size from server: {0}", payloadSize);
                    break;
                }
                const auto playbackId = acceptingIqFor.load();
                if (!playbackId) { continue; }
                memcpy(decompIn.writeBuf, r_pkt_data, payloadSize);
                if (!publishIq(payloadSize, playbackId)) { break; }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_BASEBAND_COMPRESSED) {
                const auto playbackId = acceptingIqFor.load();
                if (!playbackId) { continue; }
                size_t outCount = ZSTD_decompressDCtx(dctx.get(), decompIn.writeBuf, (size_t)DECOMP_INPUT_BUFFER_SIZE, r_pkt_data, payloadSize);
                if (ZSTD_isError(outCount)) {
                    flog::error("Failed to decompress server baseband packet: {0}", ZSTD_getErrorName(outCount));
                    break;
                }
                if (outCount > (size_t)DECOMP_INPUT_BUFFER_SIZE || (outCount != 0 && outCount < SAMPLE_STREAM_HEADER_SIZE)) {
                    flog::error("Invalid decompressed baseband size from server: {0}", outCount);
                    break;
                }
                if (outCount && !publishIq(outCount, playbackId)) { break; }
            }
            else if (r_pkt_hdr->type == PACKET_TYPE_ERROR) {
                uint8_t err = (r_pkt_hdr->size > sizeof(PacketHeader)) ? r_pkt_data[0] : ERROR_INVALID_PACKET;
                if (err == ERROR_UPSTREAM_SOURCE_FAILED && protocolReady) {
                    uint64_t playbackId = 0;
                    size_t offset = 1;
                    if (recoverableSourceErrors) {
                        offset += sizeof(playbackId);
                        if (payloadSize < offset || payloadSize > offset + SERVER_SOURCE_ERROR_MAX_BYTES) { break; }
                        memcpy(&playbackId, r_pkt_data + 1, sizeof(playbackId));
                        if (!playbackId) { break; }
                    }
                    std::string message = "The upstream SDR source failed";
                    if (payloadSize > offset && payloadSize <= offset + SERVER_SOURCE_ERROR_MAX_BYTES) {
                        message += ": ";
                        message.append(reinterpret_cast<const char*>(r_pkt_data + offset), payloadSize - offset);
                    }
                    if (playbackId) {
                        auto expected = playbackId;
                        if (acceptingIqFor.compare_exchange_strong(expected, 0)) {
                            pendingSourceFailure.publish({playbackId, std::move(message)});
                        }
                        continue;
                    }
                    upstreamErrorMessage = std::move(message);
                    hasUpstreamError = true;
                    break;
                }
                flog::error("SDRIAK Server Error: {0}", err);
                if (err == ERROR_AUTH_REQUIRED || err == ERROR_AUTH_FAILED) {
                    authFailed = true;
                    authCnd.notify_all();
                    cancelAllWaiters();
                }
                if (!protocolReady.load() && (err == ERROR_PROTOCOL_MISMATCH || err == ERROR_INVALID_COMMAND)) {
                    helloRejected = true;
                    cancelAllWaiters();
                }
            }
            else {
                flog::error("Invalid packet type: {0}", r_pkt_hdr->type);
            }
        }

        // Connection is gone. Close the socket so isOpen() reports it — the
        // GUI stops issuing commands into the dead session (each of which
        // would block for the full protocol timeout) and shows Disconnected —
        // then release anyone still waiting for an ACK.
        sock->close();
        cancelAllWaiters();
        authCnd.notify_all();
    }

    int Client::hello(const AuthKey* authKey, const std::atomic<bool>* cancellation) {
        if (cancellation && cancellation->load()) { return CONN_ERR_CANCELLED; }
        if (!isOpen()) { return CONN_ERR_TIMEOUT; }

        auto waiter = awaitCommandAck(COMMAND_HELLO);
        {
            std::lock_guard lck(sendMtx);
            HelloPayload hello = makeHelloPayload(SERVER_PROTOCOL_CAP_HEARTBEAT | SERVER_PROTOCOL_CAP_AUTH |
                                                   SERVER_PROTOCOL_CAP_SOURCE_ERROR | SERVER_PROTOCOL_CAP_MENU_INVALIDATION |
                                                    SERVER_PROTOCOL_CAP_RECOVERABLE_SOURCE_ERROR | SERVER_PROTOCOL_CAP_BOUNDED_STARTUP_INT);
            memcpy(s_cmd_data, &hello, sizeof(hello));
            sendCommandLocked(COMMAND_HELLO, sizeof(hello));
        }

        if (!waiter->await(PROTOCOL_TIMEOUT_MS, cancellation)) {
            forgetCommandAck(waiter);
            if (cancellation && cancellation->load()) { return CONN_ERR_CANCELLED; }
            if (serverBusy) { return CONN_ERR_BUSY; }
            if (helloRejected) { throw std::runtime_error(incompatibleServerMessage()); }
            return CONN_ERR_PROTOCOL;
        }

        const auto& payload = waiter->data();
        if (payload.size() != sizeof(HelloPayload)) { return CONN_ERR_PROTOCOL; }

        HelloPayload hello;
        memcpy(&hello, payload.data(), sizeof(hello));
        if (!isCompatibleHello(hello)) {
            if (hello.magic != SERVER_PROTOCOL_MAGIC) { return CONN_ERR_PROTOCOL; }
            throw std::runtime_error(incompatibleServerMessage(&hello));
        }

        // The worker's dead-link watchdog only arms once protocolReady is
        // also set: the server doesn't heartbeat during the handshake.
        serverHeartbeat = (hello.capabilities & SERVER_PROTOCOL_CAP_HEARTBEAT) != 0;
        recoverableSourceErrors = (hello.capabilities & SERVER_PROTOCOL_CAP_RECOVERABLE_SOURCE_ERROR) != 0;

        if ((hello.capabilities & SERVER_PROTOCOL_CAP_AUTH) != 0) {
            if (!authKey) { return CONN_ERR_AUTH; }
            int res = authenticate(*authKey, cancellation);
            if (res < 0) { return res; }
        }

        protocolReady = true;
        return 0;
    }

    int Client::authenticate(const AuthKey& authKey, const std::atomic<bool>* cancellation) {
        std::array<uint8_t, SERVER_AUTH_CHALLENGE_SIZE> challenge{};
        {
            std::unique_lock lck(authMtx);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(PROTOCOL_TIMEOUT_MS);
            while (!authChallengeReady && !authFailed.load() && isOpen()) {
                if (cancellation && cancellation->load()) { return CONN_ERR_CANCELLED; }
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) { return CONN_ERR_TIMEOUT; }
                authCnd.wait_until(lck, std::min(deadline, now + std::chrono::milliseconds(50)));
            }
            if (authFailed.load() || !authChallengeReady || !isOpen()) { return CONN_ERR_AUTH; }
            challenge = authChallenge;
            authChallengeReady = false;
        }

        std::array<uint8_t, SERVER_AUTH_RESPONSE_SIZE> response{};
        crypto::hmacSha256(authKey.data(), authKey.size(), challenge.data(), challenge.size(), response.data());

        authFailed = false;
        auto waiter = awaitCommandAck(COMMAND_AUTH_RESPONSE);
        {
            std::lock_guard lck(sendMtx);
            memcpy(s_cmd_data, response.data(), response.size());
            sendCommandLocked(COMMAND_AUTH_RESPONSE, (int)response.size());
        }

        std::fill(response.begin(), response.end(), 0);

        if (!waiter->await(PROTOCOL_TIMEOUT_MS, cancellation)) {
            forgetCommandAck(waiter);
            if (cancellation && cancellation->load()) { return CONN_ERR_CANCELLED; }
            // The server answers a valid response with COMMAND_DISCONNECT if
            // another client claimed the slot during the handshake.
            if (serverBusy.load()) { return CONN_ERR_BUSY; }
            return authFailed.load() ? CONN_ERR_AUTH : CONN_ERR_TIMEOUT;
        }

        return 0;
    }

    int Client::getUI(const std::atomic<bool>* cancellation) {
        if (cancellation && cancellation->load()) { return CONN_ERR_CANCELLED; }
        if (!isOpen()) { return -1; }
        auto waiter = requestMenu();
        if (!waiter) { return CONN_ERR_TIMEOUT; }
        if (!waiter->await(PROTOCOL_TIMEOUT_MS, cancellation)) {
            // Drop the abandoned waiter, otherwise a late ACK for this request
            // would be delivered to a later same-command waiter.
            forgetCommandAck(waiter);
            if (cancellation && cancellation->load()) { return CONN_ERR_CANCELLED; }
            if (!serverBusy) { flog::error("Timeout out after asking for UI"); };
            return serverBusy ? CONN_ERR_BUSY : CONN_ERR_TIMEOUT;
        }
        return applyMenu(waiter->data()) ? 0 : CONN_ERR_INVALID_MENU;
    }

    bool Client::sendPacketLocked(PacketType type, int len) {
        s_pkt_hdr->type = type;
        s_pkt_hdr->size = sizeof(PacketHeader) + len;
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        size_t sent = 0;
        while (sent < s_pkt_hdr->size && sock->isOpen() && std::chrono::steady_clock::now() < deadline) {
            const int count = sock->send(sbuffer.get() + sent, s_pkt_hdr->size - sent);
            if (count > 0) { sent += count; }
            else { std::this_thread::sleep_for(2ms); }
        }
        if (sent == s_pkt_hdr->size) { return true; }
        // A partial write makes this TCP stream unusable for another command.
        sock->close();
        return false;
    }

    bool Client::sendCommandLocked(Command cmd, int len) {
        s_cmd_hdr->cmd = cmd;
        return sendPacketLocked(PACKET_TYPE_COMMAND, sizeof(CommandHeader) + len);
    }

    void Client::sendCommandAckLocked(Command cmd, int len) {
        s_cmd_hdr->cmd = cmd;
        sendPacketLocked(PACKET_TYPE_COMMAND_ACK, sizeof(CommandHeader) + len);
    }

    bool Client::sendCommand(Command cmd, int len) {
        std::lock_guard lck(sendMtx);
        return sendCommandLocked(cmd, len);
    }

    void Client::sendCommandAck(Command cmd, int len) {
        std::lock_guard lck(sendMtx);
        sendCommandAckLocked(cmd, len);
    }

    std::shared_ptr<PacketWaiter> Client::awaitCommandAck(Command cmd) {
        auto waiter = std::make_shared<PacketWaiter>();
        std::lock_guard lck(waitersMtx);
        commandAckWaiters[waiter] = cmd;
        return waiter;
    }

    void Client::cancelAllWaiters() {
        std::lock_guard lck(waitersMtx);
        for (auto& [waiter, cmd] : commandAckWaiters) {
            waiter->cancel();
        }
        commandAckWaiters.clear();
    }

    void Client::forgetCommandAck(const std::shared_ptr<PacketWaiter>& waiter) {
        std::lock_guard lck(waitersMtx);
        commandAckWaiters.erase(waiter);
    }

    void Client::dHandler(dsp::complex_t *data, int count, void *ctx) {
        Client* _this = (Client*)ctx;
        memcpy(_this->output->writeBuf, data, count * sizeof(dsp::complex_t));
        _this->output->swap(count);
    }

    std::shared_ptr<Client> connect(std::string host, uint16_t port, dsp::stream<dsp::complex_t>* out, const std::string& password, int timeoutMS, const std::atomic<bool>* cancellation, bool viaProxy) {
        return std::make_shared<Client>(viaProxy ? net::proxy::connectSocket(host, port, timeoutMS) : net::connect(host, port, timeoutMS), out, password, cancellation);
    }

    std::shared_ptr<Client> connect(std::string host, uint16_t port, dsp::stream<dsp::complex_t>* out, const AuthKey& authKey, int timeoutMS, const std::atomic<bool>* cancellation, bool viaProxy) {
        return std::make_shared<Client>(viaProxy ? net::proxy::connectSocket(host, port, timeoutMS) : net::connect(host, port, timeoutMS), out, authKey, cancellation);
    }
}
