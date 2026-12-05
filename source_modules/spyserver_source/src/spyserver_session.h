#pragma once

#include "spyserver_client.h"
#include <utils/source_session.h>

#include <string>

namespace spyserver {
    struct Endpoint {
        std::string host;
        uint16_t port;
        bool viaProxy;
    };

    using Session = SourceSession<SpyServerClientClass>;

    std::unique_ptr<Session> openSession(Endpoint endpoint, std::shared_ptr<dsp::stream<dsp::complex_t>> output,
                                         SpyServerClientClass::Callbacks callbacks = {});
}
