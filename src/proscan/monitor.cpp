#include "monitor.h"
#include "profile_defaults.h"
#if defined(PROSCAN_VPN_PROBE)
#include "esp_probe.h"
#endif

#include <algorithm>
#include <cstring>

#if defined(PROSCAN_CLASSIC_CYD)
#include <esp_wifi.h>

extern "C" esp_err_t __real_esp_wifi_init(const wifi_init_config_t* config);

extern "C" esp_err_t __wrap_esp_wifi_init(const wifi_init_config_t* config) {
    // RSOIP's low bit rate can share SRAM with Classic Bluetooth using
    // fewer Wi-Fi buffers than Arduino's general-purpose defaults.
    auto tuned = *config;
    tuned.static_rx_buf_num = 2;
    tuned.dynamic_rx_buf_num = 8;
    tuned.dynamic_tx_buf_num = 8;
    tuned.ampdu_rx_enable = false;
    tuned.ampdu_tx_enable = false;
    tuned.rx_ba_win = 2;
    return __real_esp_wifi_init(&tuned);
}
#endif

namespace proscan {
namespace {

constexpr std::uint32_t joinTimeout = 8000;
constexpr std::uint32_t failureSettleTime = 750;
constexpr std::uint32_t homeScanInterval = 12000;

bool joinFailed(wl_status_t status) {
    return status == WL_NO_SSID_AVAIL || status == WL_CONNECT_FAILED;
}

#if !defined(PROSCAN_CLASSIC_CYD)
wifi_band_mode_t bandFor(const char* ssid, ProfileSelection selection) {
    if (std::strcmp(ssid, PROSCAN_HOME_5GHZ_SSID) == 0) return WIFI_BAND_MODE_5G_ONLY;
    if (selection == ProfileSelection::Away && std::strcmp(ssid, PROSCAN_AWAY_24GHZ_SSID) == 0)
        return WIFI_BAND_MODE_2G_ONLY;
    return WIFI_BAND_MODE_AUTO;
}
#endif

}  // namespace

void Monitor::configure(const Endpoint& home, const Endpoint& away) {
    close();
    if (homeScanPending_) {
        WiFi.scanDelete();
        homeScanPending_ = false;
    }
    endpoints_[0] = home;
    endpoints_[1] = away;
    const unsigned preferred = selection_ == ProfileSelection::Away ? 1 : 0;
    profile_ = selection_ == ProfileSelection::Auto && !home.configured() && away.configured() ? 1 : preferred;
    wifiJoining_ = false;
    WiFi.disconnect();
    nextAttempt_ = millis();
    state_ = endpoints_[profile_].configured() ? LinkState::Wifi : LinkState::Setup;
}

void Monitor::close() {
    socket_.stop();
    parser_.reset();
    open_ = false;
}

void Monitor::reconnect() {
    close();
    if (state_ != LinkState::Setup && WiFi.status() == WL_CONNECTED) {
        nextAttempt_ = millis();
        state_ = LinkState::Connecting;
    }
}

void Monitor::setAwayVpn(bool enabled) {
    if (awayVpn_ == enabled) return;
    awayVpn_ = enabled;
    if (profile_ == 1) reconnect();
}

void Monitor::selectProfile(ProfileSelection selection) {
    const unsigned target = selection == ProfileSelection::Away ? 1 : 0;
    if (selection != ProfileSelection::Auto && !endpoints_[target].configured()) return;
    const bool leavingAwayLock = selection_ == ProfileSelection::Away && selection == ProfileSelection::Auto;
    selection_ = selection;
    if (selection == ProfileSelection::Auto) {
        nextHomeScan_ = millis();
        if (leavingAwayLock && endpoints_[0].configured()) {
            close();
            joinProfile(0, millis());
            return;
        }
        if (state_ != LinkState::Setup) return;
        const unsigned available = endpoints_[0].configured() ? 0 : 1;
        if (endpoints_[available].configured()) joinProfile(available, millis());
    } else if (target != profile_ || state_ == LinkState::Setup) {
        close();
        joinProfile(target, millis());
    }
}

void Monitor::joinProfile(unsigned profile, std::uint32_t now) {
    if (homeScanPending_) {
        WiFi.scanDelete();
        homeScanPending_ = false;
    }
    profile_ = profile;
    const auto& endpoint = endpoints_[profile_];
    Serial.printf("Trying %s Wi-Fi\n", profile_ == 1 ? "Away" : "Home");
#if defined(PROSCAN_CLASSIC_CYD)
    // Keep the 2.4 GHz driver allocated while sharing memory with Bluetooth.
    const bool stationReady = WiFi.STA.begin(false);
    if (stationReady) WiFi.STA.disconnect(false, 1000);
#else
    // Stop the association before changing the station's frequency band.
    const bool stationReady = WiFi.STA.end() && WiFi.STA.begin(false) &&
        WiFi.setBandMode(bandFor(endpoint.ssid, selection_));
#endif
    if (!stationReady || !WiFi.STA.connect(endpoint.ssid, endpoint.password)) {
        Serial.println("Could not start Wi-Fi join; will retry");
    }
    wifiStarted_ = now;
    wifiJoining_ = true;
    state_ = LinkState::Wifi;
}

bool Monitor::returnHome(std::uint32_t now) {
    const bool preferHome = profile_ == 1 && selection_ == ProfileSelection::Auto && endpoints_[0].configured();
    if (!homeScanPending_) {
        if (!preferHome) return false;
        if (static_cast<int32_t>(now - nextHomeScan_) >= 0) {
            nextHomeScan_ = now + homeScanInterval;
            homeScanPending_ = WiFi.scanNetworks(true, true, false, 35, homeChannel_, endpoints_[0].ssid) == WIFI_SCAN_RUNNING;
        }
        return false;
    }
    const auto results = WiFi.scanComplete();
    if (results == WIFI_SCAN_RUNNING) return false;
    homeScanPending_ = false;
    const bool found = preferHome && results > 0 && WiFi.SSID(0) == endpoints_[0].ssid;
    WiFi.scanDelete();
    if (found) {
        close();
        joinProfile(0, now);
    }
    return found;
}

void Monitor::poll() {
    if (state_ == LinkState::Setup) return;
    const std::uint32_t now = millis();
    const auto wifiStatus = WiFi.status();
    if (wifiStatus != WL_CONNECTED) {
        if (open_) close();
        const unsigned alternate = profile_ ^ 1;
        const bool hasAlternate = selection_ == ProfileSelection::Auto && endpoints_[alternate].configured();
        if (!wifiJoining_) {
            // After losing an established link, try the other profile first.
            joinProfile(state_ != LinkState::Wifi && hasAlternate ? alternate : profile_, now);
        } else {
            const auto elapsed = now - wifiStarted_;
            const auto timeout = selection_ == ProfileSelection::Away ? 14000u : joinTimeout;
            if (elapsed >= timeout ||
                (hasAlternate && elapsed >= failureSettleTime && joinFailed(wifiStatus))) {
                joinProfile(hasAlternate ? alternate : profile_, now);
            }
        }
        return;
    }

    wifiJoining_ = false;
    if (state_ == LinkState::Wifi) {
        const auto channel = WiFi.channel();
        Serial.printf("Wi-Fi joined on channel %d\n", static_cast<int>(channel));
        if (profile_ == 0) homeChannel_ = channel;
        nextHomeScan_ = now + homeScanInterval;
        nextAttempt_ = now;
    }
    if (returnHome(now)) return;
#if defined(PROSCAN_VPN_PROBE)
    if (profile_ == 1 && awayVpn_ && !vpnProbeReady()) {
#else
    if (profile_ == 1 && awayVpn_) {
#endif
        if (open_) close();
        state_ = LinkState::Connecting;
        return;
    }
    if (!open_) {
        state_ = LinkState::Connecting;
        if (static_cast<std::int32_t>(now - nextAttempt_) < 0) return;
#if defined(PROSCAN_VPN_PROBE)
        if (profile_ == 1 && awayVpn_) {
            const int fd = takeProScanTunnelSocket();
            if (fd < 0) return;
            socket_ = WiFiClient(fd);
            nextAttempt_ = now + 2000;
        } else
#endif
        {
            nextAttempt_ = now + 2000;
            const auto& endpoint = endpoints_[profile_];
            IPAddress address;
            const bool connected = address.fromString(endpoint.host)
                ? socket_.connect(address, endpoint.port, 250)
                : socket_.connect(endpoint.host, endpoint.port, 250);
            if (!connected) return;
        }
        socket_.setNoDelay(true);
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(monitorHandshake.data());
        if (socket_.write(bytes, monitorHandshake.size()) != monitorHandshake.size()) {
            close();
            return;
        }
        open_ = true;
        lastInput_ = millis();
        return;
    }

    char input[512];
    for (unsigned read = 0; read < 8; ++read) {
        const int count = std::min(socket_.available(), static_cast<int>(sizeof(input)));
        if (count <= 0) break;
        const int received = socket_.read(reinterpret_cast<std::uint8_t*>(input), count);
        if (received <= 0) break;
        lastInput_ = millis();
        if (!parser_.feed({input, static_cast<std::size_t>(received)}, *this)) {
            close();
            state_ = LinkState::Connecting;
            return;
        }
    }
    if (!socket_.connected() || millis() - lastInput_ >= 10000) {
        close();
        state_ = LinkState::Connecting;
    }
}

bool Monitor::onFrame(Frame frame) {
    if (state_ != LinkState::Monitor) {
        if (frame.kind != FrameKind::Data || !isSds200MonitorReply(frame.payload)) return false;
        state_ = LinkState::Monitor;
        return true;
    }
    return consumer_.onFrame(frame);
}

}  // namespace proscan
