#include "server_protocol.h"
#include <cstdio>

int main() {
    const auto current = server::makeHelloPayload(0);
    if (current.protocolMajor != 2 || current.protocolMinor != 0 ||
        !server::isCompatibleHello(current)) {
        return 1;
    }
    auto previous = current;
    previous.protocolMajor = 1;
    if (server::isCompatibleHello(previous)) {
        return 2;
    }
    std::puts("SDRIAK hello accepted protocol 2.0 and rejected protocol 1.0.");
}
