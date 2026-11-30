#pragma once

#include <WiFi.h>

#include "rsoip.h"

namespace proscan {

struct Endpoint {
    char ssid[33]{};
    char password[65]{};
    char host[254]{};
    std::uint16_t port = 5000;

    bool configured() const { return ssid[0] && host[0] && port; }
};

enum class LinkState { Setup, Wifi, Connecting, Monitor };
enum class ProfileSelection { Auto, Home, Away };

class Monitor : private FrameSink {
public:
    explicit Monitor(FrameSink& consumer) : consumer_(consumer) {}
    void configure(const Endpoint& home, const Endpoint& away);
    void reconnect();
    void poll();
    LinkState state() const { return state_; }
    unsigned profile() const { return profile_; }
    const char* targetSsid() const { return endpoints_[profile_].ssid; }
    ProfileSelection selection() const { return selection_; }
    void selectProfile(ProfileSelection selection);
    void setAwayVpn(bool enabled);

private:
    bool onFrame(Frame frame) override;
    void close();
    void joinProfile(unsigned profile, std::uint32_t now);
    bool returnHome(std::uint32_t now);

    FrameSink& consumer_;
    Endpoint endpoints_[2]{};
    unsigned profile_ = 0;
    ProfileSelection selection_ = ProfileSelection::Auto;
    bool wifiJoining_ = false;
    bool awayVpn_ = true;
    bool homeScanPending_ = false;
#if defined(PROSCAN_CLASSIC_CYD)
    uint8_t homeChannel_ = 0;
#else
    uint8_t homeChannel_ = 36;
#endif
    std::uint32_t nextHomeScan_ = 0;
    WiFiClient socket_;
    FrameParser parser_;
    LinkState state_ = LinkState::Setup;
    std::uint32_t nextAttempt_ = 0;
    std::uint32_t wifiStarted_ = 0;
    std::uint32_t lastInput_ = 0;
    bool open_ = false;
};

}  // namespace proscan
