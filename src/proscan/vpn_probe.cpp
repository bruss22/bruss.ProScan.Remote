#if defined(PROSCAN_VPN_PROBE)

#include "vpn_probe.h"
#include "ike_auth_probe.h"
#include "esp_probe.h"
#include "profile_defaults.h"

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_random.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha1.h>

#include <array>
#include <cstring>

#if !defined(PROSCAN_CLASSIC_CYD) && __has_include("proscan_vpn_secret.local.h")
#define PROSCAN_HAS_LOCAL_VPN_KEY 1
#include "proscan_vpn_secret.local.h"
#endif

namespace proscan {
namespace {

char gateway[254] = PROSCAN_VPN_GATEWAY;
constexpr uint16_t ikePort = 500;
constexpr uint16_t natPort = 4500;
constexpr uint16_t probePort = 45000;
constexpr size_t headerSize = 28;
constexpr uint8_t sa = 33, ke = 34, nonce = 40, notify = 41;
constexpr uint8_t ikeInit = 34;
constexpr uint8_t group = 20;
// Proposal 1, protocol IKE, AES-GCM-16 with a 128-bit key, HMAC-SHA-256 PRF,
// and ECP-384. AEAD uses no separate integrity transform.
constexpr uint8_t proposal[] = {
    0, 0, 0, 36, 1, 1, 0, 3,
    3, 0, 0, 12, 1, 0, 0, 20, 0x80, 14, 0, 128,
    3, 0, 0, 8, 2, 0, 0, 5,
    0, 0, 0, 8, 4, 0, 0, group
};

WiFiUDP udp;
IPAddress peer;
std::array<uint8_t, 8> spi{};
uint32_t started = 0;
bool waiting = false;
bool authenticate = false;
bool waitingAuth = false;
IkeAuthProbe authProbe;
mbedtls_mpi privateKey{};
std::array<uint8_t, 264> initialRequest{};
std::array<uint8_t, 1024> initialReply{};
std::array<uint8_t, 32> initiatorNonce{};
size_t initialReplySize = 0;
std::array<uint8_t, 300> authRequest{};
size_t authRequestSize = 0;
unsigned authRetries = 0;
std::array<uint8_t, 32> configuredPad{};
bool haveConfiguredPad = false;
bool autoAway = false;
uint32_t nextAutoAttempt = 0;
std::array<uint8_t, 4> scannerAddress{};
uint16_t scannerPort = 0;

uint16_t read16(const uint8_t* data) {
    return (uint16_t(data[0]) << 8) | data[1];
}

size_t addPayload(uint8_t* data, uint8_t next, const uint8_t* body, size_t size) {
    data[0] = next;
    data[1] = 0;
    data[2] = (size + 4) >> 8;
    data[3] = size + 4;
    std::memcpy(data + 4, body, size);
    return size + 4;
}

int randomBytes(void*, unsigned char* bytes, size_t size) {
    esp_fill_random(bytes, size);
    return 0;
}

bool makePublicKey(uint8_t* output) {
    mbedtls_ecp_group curve;
    mbedtls_ecp_point point;
    mbedtls_ecp_group_init(&curve);
    mbedtls_ecp_point_init(&point);
    uint8_t uncompressed[97];
    size_t size = 0;
    const bool success = mbedtls_ecp_group_load(&curve, MBEDTLS_ECP_DP_SECP384R1) == 0 &&
        mbedtls_ecp_gen_keypair(&curve, &privateKey, &point, randomBytes, nullptr) == 0 &&
        mbedtls_ecp_point_write_binary(&curve, &point, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                       &size, uncompressed, sizeof(uncompressed)) == 0 &&
        size == sizeof(uncompressed);
    if (success) std::memcpy(output, uncompressed + 1, 96);
    mbedtls_ecp_point_free(&point);
    mbedtls_ecp_group_free(&curve);
    return success;
}

bool makeSharedSecret(const uint8_t* key, uint8_t (&secret)[48]) {
    mbedtls_ecp_group curve;
    mbedtls_ecp_point point;
    mbedtls_mpi shared;
    mbedtls_ecp_group_init(&curve);
    mbedtls_ecp_point_init(&point);
    mbedtls_mpi_init(&shared);
    uint8_t uncompressed[97]{4};
    std::memcpy(uncompressed + 1, key, 96);
    const bool success = mbedtls_ecp_group_load(&curve, MBEDTLS_ECP_DP_SECP384R1) == 0 &&
        mbedtls_ecp_point_read_binary(&curve, &point, uncompressed, sizeof(uncompressed)) == 0 &&
        mbedtls_ecp_check_pubkey(&curve, &point) == 0 &&
        mbedtls_ecdh_compute_shared(&curve, &shared, &point, &privateKey, randomBytes, nullptr) == 0 &&
        mbedtls_mpi_write_binary(&shared, secret, sizeof(secret)) == 0;
    mbedtls_mpi_free(&shared);
    mbedtls_ecp_point_free(&point);
    mbedtls_ecp_group_free(&curve);
    return success;
}

bool natDetection(uint8_t* body, uint16_t type, const IPAddress& address, uint16_t port) {
    uint8_t input[22]{};
    std::memcpy(input, spi.data(), spi.size());
    for (unsigned i = 0; i < 4; ++i) input[16 + i] = address[i];
    input[20] = port >> 8;
    input[21] = port;
    body[2] = type >> 8;
    body[3] = type;
    return mbedtls_sha1(input, sizeof(input), body + 4) == 0;
}

bool accepted(const uint8_t* data, size_t size, IkeAuthProbe::Bytes& responderNonce, const uint8_t*& publicKey) {
    if (size < headerSize || std::memcmp(data, spi.data(), spi.size()) != 0 ||
        data[17] != 0x20 || data[18] != ikeInit || data[19] != 0x20 ||
        (data[20] | data[21] | data[22] | data[23] | data[24] | data[25]) != 0 ||
        read16(data + 26) != size) return false;

    uint8_t type = data[16];
    bool suite = false, key = false, challenge = false, natSource = false, natDestination = false;
    size_t offset = headerSize;
    while (type && offset + 4 <= size) {
        const uint8_t* payload = data + offset;
        const auto length = read16(payload + 2);
        if (length < 4 || length > size - offset) return false;
        if (type == sa && length == sizeof(proposal) + 4)
            suite = std::memcmp(payload + 4, proposal, sizeof(proposal)) == 0;
        if (type == ke && length == 104 && read16(payload + 4) == group) {
            key = true;
            publicKey = payload + 8;
        }
        if (type == nonce && length >= 20 && length <= 260) {
            challenge = true;
            responderNonce = {payload + 4, static_cast<size_t>(length - 4)};
        }
        if (type == notify && length >= 8) {
            const auto code = read16(payload + 6);
            if (code < 16384) Serial.printf("IKE notification: %u\n", static_cast<unsigned>(code));
            if (length == 28 && code == 16388) natSource = true;
            if (length == 28 && code == 16389) natDestination = true;
        }
        offset += length;
        type = payload[0];
    }
    if (type || offset != size || !suite || !key || !challenge) return false;
    Serial.printf("IKE_SA_INIT accepted; NAT notification pair: %s\n", natSource && natDestination ? "yes" : "no");
    return true;
}

void stopProbe() {
    udp.stop();
    waiting = false;
    authenticate = false;
    waitingAuth = false;
    authProbe.clear();
    authRequestSize = 0;
    mbedtls_mpi_free(&privateKey);
}

void start() {
    if (!gateway[0]) {
        Serial.println("VPN gateway not configured");
        stopProbe();
        return;
    }
    if (WiFi.hostByName(gateway, peer) != 1) {
        Serial.println("VPN gateway DNS lookup failed");
        stopProbe();
        return;
    }

    esp_fill_random(spi.data(), spi.size());
    uint8_t key[100]{0, group};
    mbedtls_mpi_init(&privateKey);
    uint8_t source[24]{}, destination[24]{};
    if (!makePublicKey(key + 4) || !natDetection(source, 16388, WiFi.localIP(), probePort) ||
        !natDetection(destination, 16389, peer, ikePort)) {
        Serial.println("VPN probe crypto initialization failed");
        stopProbe();
        return;
    }
    esp_fill_random(initiatorNonce.data(), initiatorNonce.size());

    initialRequest.fill(0);
    auto* data = initialRequest.data();
    std::memcpy(data, spi.data(), spi.size());
    data[16] = sa;
    data[17] = 0x20;
    data[18] = ikeInit;
    data[19] = 0x08;
    size_t size = headerSize;
    size += addPayload(data + size, ke, proposal, sizeof(proposal));
    size += addPayload(data + size, nonce, key, sizeof(key));
    size += addPayload(data + size, notify, initiatorNonce.data(), initiatorNonce.size());
    size += addPayload(data + size, notify, source, sizeof(source));
    size += addPayload(data + size, 0, destination, sizeof(destination));
    data[26] = size >> 8;
    data[27] = size;

    if (!udp.begin(WiFi.localIP(), probePort) || !udp.beginPacket(peer, ikePort) ||
        udp.write(data, size) != size || !udp.endPacket()) {
        Serial.println("Could not send IKE_SA_INIT");
        stopProbe();
        return;
    }
    started = millis();
    waiting = true;
    Serial.println("IKE_SA_INIT sent");
}

bool canStart() {
    if (waiting || vpnProbeReady()) Serial.println("VPN probe already running");
    else if (WiFi.status() != WL_CONNECTED) Serial.println("Join Wi-Fi before running the VPN probe");
    else return true;
    return false;
}

bool sendAuth(const uint8_t* publicKey, IkeAuthProbe::Bytes nonce) {
    uint8_t shared[48]{};
    authRequest.fill(0);  // Leading four-byte non-ESP marker for UDP/4500.
    const size_t size = makeSharedSecret(publicKey, shared)
        ? authProbe.request(initialRequest, {initialReply.data(), initialReplySize}, initiatorNonce,
                            nonce, shared, {authRequest.data() + 4, authRequest.size() - 4}) : 0;
    mbedtls_platform_zeroize(shared, sizeof(shared));
    mbedtls_mpi_free(&privateKey);
    udp.stop();
    if (!size || !udp.begin(WiFi.localIP(), natPort) || !udp.beginPacket(peer, natPort) ||
        udp.write(authRequest.data(), size + 4) != size + 4 || !udp.endPacket()) return false;
    authRequestSize = size + 4;
    authRetries = 0;
    waitingAuth = true;
    started = millis();
    Serial.println("IKE_AUTH sent on UDP 4500");
    return true;
}

}  // namespace

void startVpnProbe() { if (canStart()) start(); }

void configureVpnGateway(const char* host) {
    if (std::strcmp(gateway, host) == 0) return;
    if (vpnProbeReady()) stopEspProbe();
    if (waiting || autoAway) stopProbe();
    strlcpy(gateway, host, sizeof(gateway));
    autoAway = false;
}

void configureVpnTarget(const char* host, uint16_t port) {
    IPAddress address;
    const bool valid = address.fromString(host);
    const std::array<uint8_t, 4> next{address[0], address[1], address[2], address[3]};
    const uint16_t nextPort = valid ? port : 0;
    if (scannerAddress == next && scannerPort == nextPort) return;
    if (vpnProbeReady()) stopEspProbe();
    if (waiting || autoAway) stopProbe();
    scannerAddress = next;
    scannerPort = nextPort;
    autoAway = false;
}

void configureVpnKeyPad(const uint8_t* pad) {
    std::memcpy(configuredPad.data(), pad, configuredPad.size());
    haveConfiguredPad = true;
    if (vpnProbeReady()) stopEspProbe();
    if (waiting || autoAway) stopProbe();
    autoAway = false;
}

bool vpnKeyConfigured() {
#if defined(PROSCAN_HAS_LOCAL_VPN_KEY)
    return true;
#else
    return haveConfiguredPad;
#endif
}

void startVpnAuthProbe(const char* secret) {
    if (waiting || vpnProbeReady()) {
        Serial.println("VPN probe already running");
        return;
    }
    if (!authProbe.setSecret({reinterpret_cast<const uint8_t*>(secret), std::strlen(secret)})) {
        Serial.println("VPN shared key required");
        return;
    }
    std::memcpy(configuredPad.data(), authProbe.pskPad, configuredPad.size());
    haveConfiguredPad = true;
    authProbe.clear();
    nextAutoAttempt = millis();
    Serial.println("VPN key loaded for this power cycle");
}

void pollVpnProbe(bool away) {
#if defined(PROSCAN_HAS_LOCAL_VPN_KEY)
    if (!haveConfiguredPad) {
        static_assert(sizeof(localVpnPskPad) == configuredPad.size());
        std::memcpy(configuredPad.data(), localVpnPskPad, configuredPad.size());
        haveConfiguredPad = true;
    }
#endif
    if (!away || !scannerPort || !gateway[0] || WiFi.status() != WL_CONNECTED) {
        if (vpnProbeReady()) stopEspProbe();
        if (waiting || autoAway) stopProbe();
        autoAway = false;
        return;
    }
    if (!autoAway) {
        nextAutoAttempt = millis();
        autoAway = true;
    }
    if (vpnProbeReady()) {
        pollEspProbe(udp, peer);
        return;
    }
    if (!waiting) {
        if (haveConfiguredPad && static_cast<int32_t>(millis() - nextAutoAttempt) >= 0) {
            nextAutoAttempt = millis() + 20000;
            std::memcpy(authProbe.pskPad, configuredPad.data(), configuredPad.size());
            authenticate = true;
            start();
        }
        return;
    }
    const int packetSize = udp.parsePacket();
    if (packetSize > 0) {
        uint8_t response[1024];
        if (udp.remoteIP() == peer && udp.remotePort() == (waitingAuth ? natPort : ikePort) &&
            packetSize <= static_cast<int>(sizeof(response))) {
            const int received = udp.read(response, sizeof(response));
            if (waitingAuth) {
                // UDP/4500 can also carry ESP, NAT keepalives, and messages
                // for an older SA. Only consume the current IKE_AUTH reply.
                if (received != packetSize || received < 32 ||
                    (response[0] | response[1] | response[2] | response[3]) != 0 ||
                    std::memcmp(response + 4, initialReply.data(), 16) != 0 ||
                    response[22] != 35 || response[27] != 1) return;
                EspProbeKeys keys{};
                const bool active = authProbe.verify({response + 4, static_cast<size_t>(received - 4)},
                                     {initialReply.data(), initialReplySize}, initiatorNonce,
                                     scannerAddress.data(), scannerPort, keys) && startEspProbe(keys);
                mbedtls_platform_zeroize(&keys, sizeof(keys));
                if (active) {
                    waiting = waitingAuth = authenticate = false;
                    authProbe.clear();
                    Serial.println("IKE_AUTH and Mode Config probe passed");
                    Serial.println("VPN ProScan route ready");
                    return;
                } else {
                    Serial.println("IKE_AUTH or Mode Config was not accepted");
                }
            } else {
                IkeAuthProbe::Bytes nonce;
                const uint8_t* publicKey = nullptr;
                if (received != packetSize || !accepted(response, received, nonce, publicKey)) {
                    Serial.println("IKE_SA_INIT was not accepted");
                } else if (authenticate) {
                    initialReplySize = received;
                    std::memcpy(initialReply.data(), response, initialReplySize);
                    if (sendAuth(publicKey, nonce)) return;
                    Serial.println("Could not send IKE_AUTH");
                }
            }
            stopProbe();
            return;
        }
        udp.clear();
    }
    const auto elapsed = millis() - started;
    if (waitingAuth && authRetries < 2 && elapsed >= (authRetries == 0 ? 1000u : 3000u)) {
        ++authRetries;
        if (udp.beginPacket(peer, natPort)) {
            udp.write(authRequest.data(), authRequestSize);
            udp.endPacket();
        }
    }
    if (WiFi.status() != WL_CONNECTED || elapsed >= (waitingAuth ? 8000u : 5000u)) {
        Serial.println(waitingAuth ? "No IKE_AUTH response" : "No IKE_SA_INIT response");
        stopProbe();
    }
}

}  // namespace proscan

#endif
