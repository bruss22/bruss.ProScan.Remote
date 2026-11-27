#pragma once

#if defined(PROSCAN_VPN_PROBE)
#include <WiFiUdp.h>

#include "ike_auth_probe.h"

namespace proscan {
bool startEspProbe(const EspProbeKeys& keys);
void stopEspProbe();
bool vpnProbeReady();
void pollEspProbe(WiFiUDP& udp, IPAddress gateway);
// Returns an established TCP socket or -1 while connecting or offline.
int takeProScanTunnelSocket();
}
#endif
