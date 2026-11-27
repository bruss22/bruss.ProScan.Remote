#if defined(PROSCAN_VPN_PROBE)

#include "esp_probe.h"

#include <WiFi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <lwip/sockets.h>
#include <lwip/tcpip.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>

#include <cstring>

namespace proscan {
namespace {

constexpr uint16_t natPort = 4500;
constexpr uint16_t mtu = 1360;
constexpr size_t overhead = 32; // SPI, sequence, explicit IV and GCM tag.
struct Packet { uint16_t size; uint8_t bytes[mtu]; };
QueueHandle_t outputQueue = nullptr;
SemaphoreHandle_t netifDone = nullptr;
netif vpnInterface{};
ifreq vpnDevice{};
EspProbeKeys session{};
mbedtls_gcm_context outbound{}, inbound{};
uint32_t outboundSequence = 0, inboundSequence = 0;
uint64_t replayWindow = 0;
bool ready = false;
bool interfaceAdded = false;
int pendingSocket = -1;
uint32_t pendingSince = 0;
uint32_t nextConnect = 0;
uint32_t lastProtectedInput = 0;
uint32_t lastNatKeepalive = 0;

bool allowedIp(const uint8_t* ip, size_t size, bool outgoing) {
    if (size < 40 || (ip[0] >> 4) != 4 || ip[9] != 6 ||
        ((ip[6] & 0x3f) | ip[7]) || ((unsigned(ip[2]) << 8) | ip[3]) != size) return false;
    const size_t header = (ip[0] & 15) * 4;
    return header >= 20 && size >= header + 20 &&
        std::memcmp(ip + 12, outgoing ? session.localAddress : session.serverAddress, 4) == 0 &&
        std::memcmp(ip + 16, outgoing ? session.serverAddress : session.localAddress, 4) == 0 &&
        (((unsigned(ip[header + (outgoing ? 2 : 0)]) << 8) | ip[header + (outgoing ? 3 : 1)]) == session.serverPort);
}

err_t queuePacket(netif*, pbuf* p, const ip4_addr_t*) {
    if (p->tot_len > mtu) return ERR_BUF;
    Packet packet{};
    packet.size = pbuf_copy_partial(p, packet.bytes, p->tot_len, 0);
    if (packet.size != p->tot_len || !allowedIp(packet.bytes, packet.size, true)) return ERR_RTE;
    return xQueueSend(outputQueue, &packet, 0) == pdTRUE ? ERR_OK : ERR_MEM;
}

err_t initInterface(netif* device) {
    device->name[0] = 'v';
    device->name[1] = 'p';
    device->mtu = mtu;
    device->output = queuePacket;
    return ERR_OK;
}

void createInterface(void*) {
    ip4_addr_t address, mask, gateway;
    IP4_ADDR(&address, session.localAddress[0], session.localAddress[1], session.localAddress[2], session.localAddress[3]);
    IP4_ADDR(&mask, 255, 255, 255, 255);
    IP4_ADDR(&gateway, 0, 0, 0, 0);
    interfaceAdded = netif_add(&vpnInterface, &address, &mask, &gateway, nullptr, initInterface, tcpip_input) != nullptr;
    if (interfaceAdded) {
        netif_index_to_name(netif_get_index(&vpnInterface), vpnDevice.ifr_name);
        netif_set_link_up(&vpnInterface);
        netif_set_up(&vpnInterface);
    }
    xSemaphoreGive(netifDone);
}

void removeInterface(void*) {
    netif_set_down(&vpnInterface);
    netif_remove(&vpnInterface);
    interfaceAdded = false;
    xSemaphoreGive(netifDone);
}

void protect(WiFiUDP& udp, IPAddress gateway, Packet& packet) {
    // With a fresh key and no wrap, sequence numbers give unique explicit IVs.
    if (outboundSequence == UINT32_MAX) return;
    const uint32_t sequence = ++outboundSequence;
    uint8_t frame[mtu + overhead + 6]{};
    std::memcpy(frame, session.outboundSpi, 4);
    for (unsigned i = 0; i < 4; ++i) frame[4 + i] = sequence >> ((3 - i) * 8);
    std::memcpy(frame + 12, frame + 4, 4);
    uint8_t iv[12];
    std::memcpy(iv, session.outboundKey + 16, 4);
    std::memcpy(iv + 4, frame + 8, 8);
    unsigned length = packet.size;
    uint8_t plain[mtu + 6];
    std::memcpy(plain, packet.bytes, length);
    const unsigned padding = (4 - ((length + 2) % 4)) % 4;
    for (unsigned i = 0; i < padding; ++i) plain[length++] = i + 1;
    plain[length++] = padding;
    plain[length++] = 4;  // IPv4 tunnel mode.
    if (mbedtls_gcm_crypt_and_tag(&outbound, MBEDTLS_GCM_ENCRYPT, length, iv, sizeof(iv),
            frame, 8, plain, frame + 16, 16, frame + 16 + length) == 0 && udp.beginPacket(gateway, natPort)) {
        udp.write(frame, length + overhead);
        if (udp.endPacket() && sequence == 1) Serial.println("VPN ESP sent first protected packet");
    }
}

void unprotect(const uint8_t* frame, size_t size) {
    if (size < overhead + 2 || size > mtu + overhead + 6 ||
        std::memcmp(frame, session.inboundSpi, 4) != 0) return;
    uint32_t sequence = 0;
    for (unsigned i = 4; i < 8; ++i) sequence = (sequence << 8) | frame[i];
    if (!sequence) return;
    const auto distance = inboundSequence - sequence;
    if (sequence <= inboundSequence && (distance >= 64 || (replayWindow & (uint64_t{1} << distance)))) return;

    uint8_t iv[12], plain[mtu + 6];
    std::memcpy(iv, session.inboundKey + 16, 4);
    std::memcpy(iv + 4, frame + 8, 8);
    const size_t length = size - overhead;
    if (mbedtls_gcm_auth_decrypt(&inbound, length, iv, sizeof(iv), frame, 8,
            frame + size - 16, 16, frame + 16, plain) != 0 || plain[length - 1] != 4 ||
        plain[length - 2] > length - 2) return;
    const size_t ipSize = length - 2 - plain[length - 2];
    if (!allowedIp(plain, ipSize, false)) return;
    lastProtectedInput = millis();
    if (!inboundSequence) Serial.println("VPN ESP received first authenticated packet");
    if (sequence > inboundSequence) {
        const auto shift = sequence - inboundSequence;
        replayWindow = shift >= 64 ? 1 : (replayWindow << shift) | 1;
        inboundSequence = sequence;
    } else {
        replayWindow |= uint64_t{1} << distance;
    }
    if (pbuf* packet = pbuf_alloc(PBUF_RAW, ipSize, PBUF_RAM)) {
        if (pbuf_take(packet, plain, ipSize) != ERR_OK || tcpip_input(packet, &vpnInterface) != ERR_OK)
            pbuf_free(packet);
    }
}

}  // namespace

bool startEspProbe(const EspProbeKeys& keys) {
    if (ready) return false;
    if (!outputQueue) outputQueue = xQueueCreate(6, sizeof(Packet));
    if (!netifDone) netifDone = xSemaphoreCreateBinary();
    if (!outputQueue || !netifDone) return false;
    xQueueReset(outputQueue);
    session = keys;
    mbedtls_gcm_init(&outbound);
    mbedtls_gcm_init(&inbound);
    if (mbedtls_gcm_setkey(&outbound, MBEDTLS_CIPHER_ID_AES, session.outboundKey, 128) != 0 ||
        mbedtls_gcm_setkey(&inbound, MBEDTLS_CIPHER_ID_AES, session.inboundKey, 128) != 0 ||
        tcpip_callback(createInterface, nullptr) != ERR_OK) {
        stopEspProbe();
        return false;
    }
    xSemaphoreTake(netifDone, portMAX_DELAY);
    if (!interfaceAdded) { stopEspProbe(); return false; }
    outboundSequence = inboundSequence = 0;
    replayWindow = 0;
    lastNatKeepalive = lastProtectedInput = nextConnect = millis();
    ready = true;
    return true;
}

void stopEspProbe() {
    ready = false;
    if (pendingSocket >= 0) { lwip_close(pendingSocket); pendingSocket = -1; }
    if (interfaceAdded) {
        tcpip_callback(removeInterface, nullptr);
        xSemaphoreTake(netifDone, portMAX_DELAY);
    }
    mbedtls_gcm_free(&outbound);
    mbedtls_gcm_free(&inbound);
    mbedtls_platform_zeroize(&session, sizeof(session));
}

bool vpnProbeReady() { return ready; }

void pollEspProbe(WiFiUDP& udp, IPAddress gateway) {
    if (WiFi.status() != WL_CONNECTED || millis() - lastProtectedInput >= 30000) {
        stopEspProbe();
        udp.stop();
        Serial.println("VPN traffic stopped; restarting tunnel");
        return;
    }
    Packet packet;
    for (unsigned count = 0; count < 4 && xQueueReceive(outputQueue, &packet, 0) == pdTRUE; ++count)
        protect(udp, gateway, packet);
    for (unsigned count = 0; count < 8; ++count) {
        const int bytes = udp.parsePacket();
        if (bytes <= 0) break;
        uint8_t frame[mtu + overhead + 6];
        if (bytes <= static_cast<int>(sizeof(frame)) && udp.remoteIP() == gateway && udp.remotePort() == natPort) {
            if (udp.read(frame, bytes) == bytes) unprotect(frame, bytes);
        } else {
            udp.clear();
        }
    }
    if (millis() - lastNatKeepalive >= 15000) {
        lastNatKeepalive = millis();
        if (udp.beginPacket(gateway, natPort)) { udp.write(static_cast<uint8_t>(0xff)); udp.endPacket(); }
    }
}

int takeProScanTunnelSocket() {
    if (!ready) return -1;
    if (pendingSocket < 0) {
        if (static_cast<int32_t>(millis() - nextConnect) < 0) return -1;
        nextConnect = millis() + 1500;
        const int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd < 0) return -1;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(session.serverPort);
        std::memcpy(&address.sin_addr, session.serverAddress, 4);
        int nonblocking = 1;
        if (lwip_setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &vpnDevice, sizeof(vpnDevice)) != 0 ||
            lwip_ioctl(fd, FIONBIO, &nonblocking) != 0 ||
            (lwip_connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 && errno != EINPROGRESS)) {
            Serial.printf("VPN TCP setup failed (%d)\n", errno);
            lwip_close(fd);
            return -1;
        }
        pendingSocket = fd;
        pendingSince = millis();
        return -1;
    }
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(pendingSocket, &writable);
    timeval timeout{};
    int selected = lwip_select(pendingSocket + 1, nullptr, &writable, nullptr, &timeout);
    if (selected == 0 && millis() - pendingSince < 5000) return -1;
    const int fd = pendingSocket;
    pendingSocket = -1;
    int error = 0;
    socklen_t length = sizeof(error);
    if (selected > 0 && lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && !error) return fd;
    Serial.printf("VPN TCP connect failed (%d)\n", error);
    lwip_close(fd);
    return -1;
}

}  // namespace proscan

#endif
