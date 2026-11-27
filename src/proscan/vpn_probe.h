#pragma once
#include <cstdint>

namespace proscan {
void startVpnProbe();
void startVpnAuthProbe(const char* secret);
void configureVpnGateway(const char* host);
void configureVpnTarget(const char* host, std::uint16_t port);
void configureVpnKeyPad(const std::uint8_t* pad);
bool vpnKeyConfigured();
void pollVpnProbe(bool away);
}
