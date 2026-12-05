#include "spyserver_session.h"

#include <stdexcept>
#include <utility>

namespace spyserver {
    std::unique_ptr<Session> openSession(Endpoint endpoint, std::shared_ptr<dsp::stream<dsp::complex_t>> output,
                                         SpyServerClientClass::Callbacks callbacks) {
        return Session::open([endpoint = std::move(endpoint), output = std::move(output),
                              callbacks = std::move(callbacks)](const std::atomic<bool>& cancelled) {
            auto peer = connect(endpoint.host, endpoint.port, output.get(), 3000, endpoint.viaProxy, false, callbacks);
            if (!peer) { throw std::runtime_error("Could not connect to SpyServer"); }
            if (peer->waitForDevInfo(3000, &cancelled) || cancelled) { return peer; }
            const char* reason = peer->failureReason();
            throw std::runtime_error(*reason ? reason : "SpyServer did not send device information");
        });
    }
}
