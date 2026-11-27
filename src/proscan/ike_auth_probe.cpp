#if defined(PROSCAN_VPN_PROBE)

#include "ike_auth_probe.h"

#include <Arduino.h>
#include <esp_random.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>

extern "C" {
#include <mbedtls/constant_time.h>
}

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>

namespace proscan {
namespace {

using Bytes = IkeAuthProbe::Bytes;
using Output = IkeAuthProbe::Output;
constexpr unsigned aadSize = 32;
constexpr unsigned ivSize = 8;
constexpr unsigned tagSize = 16;
constexpr unsigned overhead = aadSize + ivSize + tagSize;
constexpr uint8_t idi = 35, idr = 36, auth = 39, config = 47, sa = 33, tsi = 44, tsr = 45, sk = 46;

unsigned read16(const uint8_t* p) { return (unsigned(p[0]) << 8) | p[1]; }

void put16(uint8_t* p, unsigned n) {
    p[0] = n >> 8;
    p[1] = n;
}

bool hmac(Bytes key, std::initializer_list<Bytes> chunks, uint8_t* result) {
    mbedtls_md_context_t md;
    mbedtls_md_init(&md);
    int error = mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    if (error == 0) error = mbedtls_md_hmac_starts(&md, key.data(), key.size());
    for (const auto bytes : chunks) {
        if (error == 0 && !bytes.empty()) error = mbedtls_md_hmac_update(&md, bytes.data(), bytes.size());
    }
    if (error == 0) error = mbedtls_md_hmac_finish(&md, result);
    mbedtls_md_free(&md);
    return error == 0;
}

bool expand(Bytes seed, Bytes ni, Bytes nr, Bytes spis, Output keys) {
    uint8_t previous[32]{};
    bool ok = true;
    for (uint8_t i = 1; ok && !keys.empty(); ++i) {
        const Bytes prefix = i == 1 ? Bytes{} : Bytes(previous);
        ok = hmac(seed, {prefix, ni, nr, spis, Bytes(&i, 1)}, previous);
        const auto count = std::min(keys.size(), sizeof(previous));
        std::copy_n(previous, count, keys.begin());
        keys = keys.subspan(count);
    }
    mbedtls_platform_zeroize(previous, sizeof(previous));
    return ok;
}

bool derive(Bytes ni, Bytes nr, Bytes spis, Bytes shared, Output keys) {
    uint8_t nonces[288];
    if (ni.size() + nr.size() > sizeof(nonces)) return false;
    std::copy(ni.begin(), ni.end(), nonces);
    std::copy(nr.begin(), nr.end(), nonces + ni.size());
    uint8_t seed[32]{};
    const bool ok = hmac({nonces, ni.size() + nr.size()}, {shared}, seed) && expand(seed, ni, nr, spis, keys);
    mbedtls_platform_zeroize(seed, sizeof(seed));
    return ok;
}

bool makeAuth(Bytes pad, Bytes key, Bytes init, Bytes nonce, Bytes identity, uint8_t* result) {
    uint8_t idHash[32]{};
    const bool ok = hmac(key, {identity}, idHash) && hmac(pad, {init, nonce, idHash}, result);
    mbedtls_platform_zeroize(idHash, sizeof(idHash));
    return ok;
}

void add(Output& out, uint8_t next, Bytes body) {
    out[0] = next;
    out[1] = 0;
    put16(out.data() + 2, body.size() + 4);
    std::copy(body.begin(), body.end(), out.begin() + 4);
    out = out.subspan(4 + body.size());
}

bool assignedIpv4(Bytes body, uint8_t (&address)[4]) {
    if (body.size() < 4 || body[0] != 2) return false;  // CFG_REPLY
    bool found = false;
    for (body = body.subspan(4); !body.empty();) {
        if (body.size() < 4) return false;
        const unsigned type = read16(body.data()) & 0x7fff;
        const unsigned length = read16(body.data() + 2);
        body = body.subspan(4);
        if (length > body.size()) return false;
        if (type == 1) {
            if (found || length != 4) return false;
            std::copy_n(body.begin(), 4, address);
            found = (address[0] | address[1] | address[2] | address[3]) != 0;
            if (!found) return false;
        }
        body = body.subspan(length);
    }
    return found;
}

bool coversTcp(Bytes body, const uint8_t* address, unsigned lowPort, unsigned highPort) {
    if (body.size() < 4) return false;
    unsigned count = body[0];
    bool found = false;
    body = body.subspan(4);
    while (count--) {
        if (body.size() < 4) return false;
        unsigned size = read16(body.data() + 2);
        if (size < 4 || size > body.size()) return false;
        if (body[0] == 7 && size == 16 && (body[1] == 0 || body[1] == 6) &&
            read16(body.data() + 4) <= lowPort && read16(body.data() + 6) >= highPort &&
            std::memcmp(address, body.data() + 8, 4) >= 0 && std::memcmp(address, body.data() + 12, 4) <= 0) found = true;
        body = body.subspan(size);
    }
    return found && body.empty();
}

}  // namespace

bool IkeAuthProbe::setSecret(Bytes secret) {
    constexpr char pad[] = "Key Pad for IKEv2";
    return !secret.empty() && hmac(secret, {Bytes(reinterpret_cast<const uint8_t*>(pad), sizeof(pad) - 1)}, pskPad);
}

std::size_t IkeAuthProbe::request(Bytes initRequest, Bytes initReply, Bytes ni, Bytes nr,
                                  Bytes shared, Output packet) {
    uint8_t keys[136]{};  // SK_d, SK_ei+salt, SK_er+salt, SK_pi, SK_pr
    const auto wipeKeys = [&] { mbedtls_platform_zeroize(keys, sizeof(keys)); };
    constexpr uint8_t identity[]{11, 0, 0, 0, 'p', 'r', 'o', 's', 'c', 'a', 'n', '-', 'c', '5'};
    uint8_t proof[36]{2};
    uint8_t childKeys[40]{};
    if (!derive(ni, nr, initReply.first(16), shared, keys) ||
        !makeAuth(pskPad, Bytes(keys + 72, 32), initRequest, nr, identity, proof + 4) ||
        !expand(Bytes(keys, 32), ni, nr, {}, childKeys)) {
        wipeKeys();
        mbedtls_platform_zeroize(childKeys, sizeof(childKeys));
        return 0;
    }
    std::copy_n(childKeys, 20, proposedChild.outboundKey);
    std::copy_n(childKeys + 20, 20, proposedChild.inboundKey);
    mbedtls_platform_zeroize(childKeys, sizeof(childKeys));
    std::copy_n(keys + 52, 20, responderEncryption);
    std::copy_n(keys + 104, 32, responderPrf);

    // CFG_REQUEST with a zero-length INTERNAL_IP4_ADDRESS attribute.
    constexpr uint8_t configRequest[]{1, 0, 0, 0, 0, 1, 0, 0};
    uint8_t espProposal[]{0,0,0,32,1,3,4,2, 0,0,0,0,
                          3,0,0,12,1,0,0,20,0x80,14,0,128, 0,0,0,8,5,0,0,0};
    esp_fill_random(espProposal + 8, 4);
    espProposal[8] |= 0x80;  // Avoid reserved low SPI values.
    std::copy_n(espProposal + 8, 4, proposedChild.inboundSpi);
    // IPv4 range and any port. This probe does not install the negotiated Child SA.
    constexpr uint8_t selector[]{1,0,0,0, 7,0,0,16, 0,0,255,255, 0,0,0,0, 255,255,255,255};
    uint8_t plain[176]{};
    Output next(plain);
    add(next, auth, identity);
    add(next, config, proof);
    add(next, sa, configRequest);
    add(next, tsi, espProposal);
    add(next, tsr, selector);
    add(next, 0, selector);
    const size_t length = sizeof(plain) - next.size() + 1;
    const size_t total = overhead + length;
    if (packet.size() < total) { wipeKeys(); return 0; }
    std::fill(packet.begin(), packet.begin() + total, 0);
    std::copy_n(initReply.begin(), 16, packet.begin());
    packet[16] = sk;
    packet[17] = 0x20;
    packet[18] = 35;
    packet[19] = 0x08;
    packet[23] = 1;
    put16(packet.data() + 26, total);
    packet[28] = idi;
    put16(packet.data() + 30, total - 28);
    uint8_t iv[12];
    std::copy_n(keys + 48, 4, iv);
    esp_fill_random(iv + 4, ivSize);
    std::copy_n(iv + 4, ivSize, packet.data() + aadSize);
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    const bool ok = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, keys + 32, 128) == 0 &&
        mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, length, iv, sizeof(iv),
            packet.data(), aadSize, plain, packet.data() + aadSize + ivSize, tagSize,
            packet.data() + total - tagSize) == 0;
    mbedtls_gcm_free(&gcm);
    wipeKeys();
    return ok ? total : 0;
}

bool IkeAuthProbe::verify(Bytes response, Bytes initReply, Bytes ni, const uint8_t* server, uint16_t port, EspProbeKeys& child) {
    if (response.size() <= overhead || response.size() > 1024 ||
        !std::equal(initReply.begin(), initReply.begin() + 16, response.begin()) ||
        response[16] != sk || response[17] != 0x20 || response[18] != 35 || response[19] != 0x20 ||
        response[20] || response[21] || response[22] || response[23] != 1 || response[24] || response[25] ||
        read16(response.data() + 26) != response.size() || read16(response.data() + 30) != response.size() - 28) {
        Serial.println("IKE_AUTH response header was not accepted");
        return false;
    }
    uint8_t iv[12];
    std::copy_n(responderEncryption + 16, 4, iv);
    std::copy_n(response.begin() + aadSize, ivSize, iv + 4);
    uint8_t plain[1024];
    const size_t length = response.size() - overhead;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    const bool opened = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, responderEncryption, 128) == 0 &&
        mbedtls_gcm_auth_decrypt(&gcm, length, iv, sizeof(iv), response.data(), aadSize,
            response.data() + response.size() - tagSize, tagSize, response.data() + aadSize + ivSize, plain) == 0;
    mbedtls_gcm_free(&gcm);
    if (!opened || plain[length - 1] >= length) {
        Serial.println("IKE_AUTH response encryption check failed");
        return false;
    }
    Bytes payloads(plain, length - 1 - plain[length - 1]);
    Bytes identity, proof, modeConfig, selectedSa, initiatorSelector, responderSelector;
    unsigned notification = 0;
    for (uint8_t type = response[28]; type;) {
        if (payloads.size() < 4) return false;
        const auto size = read16(payloads.data() + 2);
        if (size < 4 || size > payloads.size()) return false;
        const auto body = payloads.subspan(4, size - 4);
        if (type == idr) identity = body;
        else if (type == auth) proof = body;
        else if (type == config) modeConfig = body;
        else if (type == sa) selectedSa = body;
        else if (type == tsi) initiatorSelector = body;
        else if (type == tsr) responderSelector = body;
        else if (type == 41 && body.size() >= 4 && read16(body.data() + 2) < 16384)
            notification = read16(body.data() + 2);
        type = payloads[0];
        payloads = payloads.subspan(size);
    }
    if (!payloads.empty()) return false;
    if (notification) Serial.printf("IKE_AUTH error notification: %u\n", notification);
    uint8_t expected[32];
    if (identity.size() <= 4 || proof.size() != 36 || proof[0] != 2 ||
        !makeAuth(pskPad, responderPrf, initReply, ni, identity, expected) ||
        mbedtls_ct_memcmp(expected, proof.data() + 4, sizeof(expected)) != 0) {
        Serial.println("IKE_AUTH responder identity or PSK proof did not verify");
        return false;
    }
    Serial.println("FortiGate PSK authentication verified");
    uint8_t address[4];
    if (!assignedIpv4(modeConfig, address)) return false;
    Serial.printf("Mode Config assigned %u.%u.%u.%u\n", unsigned(address[0]), unsigned(address[1]),
                  unsigned(address[2]), unsigned(address[3]));
    constexpr uint8_t espHeader[]{0,0,0,32,1,3,4,2};
    constexpr uint8_t espTransforms[]{3,0,0,12,1,0,0,20,0x80,14,0,128, 0,0,0,8,5,0,0,0};
    if (notification || selectedSa.size() != 32 ||
        std::memcmp(selectedSa.data(), espHeader, sizeof(espHeader)) != 0 ||
        std::memcmp(selectedSa.data() + 12, espTransforms, sizeof(espTransforms)) != 0 ||
        !coversTcp(initiatorSelector, address, 49152, 65535) ||
        !coversTcp(responderSelector, server, port, port)) {
        Serial.println("Negotiated ESP policy does not cover the ProScan connection");
        return false;
    }
    std::copy_n(address, 4, proposedChild.localAddress);
    std::copy_n(server, 4, proposedChild.serverAddress);
    proposedChild.serverPort = port;
    std::copy_n(selectedSa.begin() + 8, 4, proposedChild.outboundSpi);
    child = proposedChild;
    return true;
}

void IkeAuthProbe::clear() { mbedtls_platform_zeroize(this, sizeof(*this)); }

}  // namespace proscan

#endif
