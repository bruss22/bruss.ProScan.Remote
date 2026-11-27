#pragma once

#include <cstdint>
#include <span>

namespace proscan {

struct EspProbeKeys {
    std::uint8_t localAddress[4]{};
    std::uint8_t inboundSpi[4]{};
    std::uint8_t outboundSpi[4]{};
    std::uint8_t inboundKey[20]{};
    std::uint8_t outboundKey[20]{};
    std::uint8_t serverAddress[4]{};
    std::uint16_t serverPort = 0;
};

// One PSK-authenticated IKE_AUTH exchange. No ESP data path is installed.
struct IkeAuthProbe {
    using Bytes = std::span<const std::uint8_t>;
    using Output = std::span<std::uint8_t>;

    bool setSecret(Bytes secret);
    std::size_t request(Bytes initRequest, Bytes initReply, Bytes ni, Bytes nr,
                        Bytes shared, Output packet);
    bool verify(Bytes response, Bytes initReply, Bytes ni, const std::uint8_t* server, std::uint16_t port, EspProbeKeys& child);
    void clear();

    std::uint8_t pskPad[32]{};
    std::uint8_t responderEncryption[20]{};
    std::uint8_t responderPrf[32]{};
    EspProbeKeys proposedChild{};
};

}  // namespace proscan
