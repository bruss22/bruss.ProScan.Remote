#include <Arduino.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#if defined(PROSCAN_CLASSIC_CYD)
#include <SPI.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <XPT2046_Touchscreen.h>
#endif
#include <mbedtls/platform_util.h>

#include "audio.h"
#include "monitor.h"
#include "muted_skull.h"
#include "profile_defaults.h"
#include "touch_cal.h"
#if defined(PROSCAN_VPN_PROBE)
#include "vpn_probe.h"
#include "esp_probe.h"
#endif

// minimp3 keeps its MPEG scratch buffers on the caller's stack.
#if defined(PROSCAN_CLASSIC_CYD)
SET_LOOP_TASK_STACK_SIZE(22528)
#else
SET_LOOP_TASK_STACK_SIZE(32768)
#endif

namespace {

using namespace proscan;

uint8_t rotation = 1;
constexpr int displayModeRowY = 95;
constexpr int displayRotationRowY = 159;
constexpr int departmentY = 54;
constexpr int scannerBandHeight = 64;
constexpr int frequencyY = departmentY + 2 * scannerBandHeight;
constexpr int levelsY = 200;
constexpr int controlsX = 3;
constexpr int controlsY = 209;
constexpr int controlWidth = 79;
constexpr int controlHeight = 31;
constexpr int controlsPerRow = 4;
constexpr int displayMenuX = 8;
constexpr int displayMenuY = 89;
constexpr int displayOptionWidth = 60;
constexpr int displayOptionCount = 5;
constexpr int displayOptionHeight = 54;
constexpr uint16_t background = TFT_BLACK;
constexpr uint16_t receive = 0xFA89;    // Red

struct Palette {
    uint16_t accent;
    uint16_t secondary;
    uint16_t separator;
};

constexpr Palette nightPalette{0x05FE, 0x04B7, 0x022B};
constexpr Palette dayPalette{TFT_WHITE, TFT_YELLOW, 0x9CF3};
const Palette* palette = &nightPalette;

TFT_eSPI screen;
#if defined(PROSCAN_CLASSIC_CYD)
constexpr int touchChipSelect = 33;
SPIClass touchBus(HSPI);
XPT2046_Touchscreen touch(touchChipSelect, 36);
bool bluetoothEnabled = true;
bool bluetoothRecovered = false;
RTC_NOINIT_ATTR uint32_t bluetoothBootMarker;
constexpr uint32_t bluetoothMarker = 0x42544132;
char bluetoothReceiver[65]{};
constexpr int audioSettingsRowY = 127;
#endif
Preferences preferences;
TouchFit::Fit touchFit{};
Endpoint profiles[2];
Endpoint pending;
unsigned editProfile = 0;
constexpr const char* profileKeys[] = {"home", "away"};
uint8_t brightness = 180;
uint8_t volume = 50;
bool mute = false;
bool calibrated = false;
bool controlsDirty = true;
bool profileMenuOpen = false;
bool displayMenuOpen = false;
bool mutedSaverVisible = false;
uint32_t mutedWakeUntil = 0;
enum class SettingsPage { Closed, Root, Network, Home, Away, Audio, Editor, Proposals };
enum class EditField { Ssid, WifiPassword, Server, Gateway, VpnKey, BluetoothReceiver };
SettingsPage settingsPage = SettingsPage::Closed;
#if defined(PROSCAN_VPN_PROBE)
bool awayVpnEnabled = true;
#else
constexpr bool awayVpnEnabled = false;
#endif
char vpnGateway[254] = PROSCAN_VPN_GATEWAY;
SettingsPage editorParent = SettingsPage::Home;
EditField editField = EditField::Ssid;
char editorValue[272]{};
size_t editorLength = 0;
unsigned keyboardMode = 0;
const char* editorError = nullptr;
Speaker speaker;

void copyLabel(char* dest, size_t capacity, std::string_view text) {
    while (text.starts_with(' ')) text.remove_prefix(1);
    size_t length = 0;
    while (!text.empty() && length + 1 < capacity) {
        const auto ch = static_cast<unsigned char>(text.front());
        dest[length++] = ch >= 32 && ch <= 126 ? ch : ' ';
        if (ch == '&') {
            struct Entity { std::string_view name; char value; };
            constexpr Entity entities[] = {{"&amp;", '&'}, {"&apos;", '\''}, {"&quot;", '"'},
                                           {"&lt;", '<'}, {"&gt;", '>'}};
            for (const auto& entity : entities) {
                if (text.starts_with(entity.name)) {
                    dest[length - 1] = entity.value;
                    text.remove_prefix(entity.name.size() - 1);
                    break;
                }
            }
        }
        text.remove_prefix(1);
    }
    dest[length] = '\0';
}

struct ScannerDisplay {
    char department[80]{};
    char channel[80]{};
    char mode[24]{};
    char protocol[12]{};
    char frequency[23]{};
    char id[24]{};
    char rssi[10]{};
    unsigned signal = 0;
    bool receiving = false;
};

class DisplayFeed : public FrameSink {
public:
    bool onFrame(Frame frame) override {
        if (frame.kind == FrameKind::Audio) {
            AudioChunk chunk{};
            if (parseAudio(frame.payload, chunk)) speaker.append(chunk);
            return true;
        }
        if (!frame.payload.starts_with("PS30")) return true;
        ScannerUpdate update{};
        if (!parseScannerUpdate(frame.payload, update)) return true;
        ++updates_;

        const auto get = [&](std::string_view tag, std::string_view key) {
            return scannerAttribute(update.xml, tag, key);
        };
        copyLabel(current.department, sizeof(current.department), get("Department", "Name"));
        auto channel = get("TGID", "Name");
        if (channel.empty()) channel = get("Channel", "Name");
        copyLabel(current.channel, sizeof(current.channel), channel);
        copyLabel(current.mode, sizeof(current.mode), get("ScannerInfo", "Mode"));
        copyLabel(current.protocol, sizeof(current.protocol), get("Property", "P25Status"));
        auto frequency = get("SiteFrequency", "Freq");
        if (frequency.empty()) frequency = get("Channel", "Freq");
        copyLabel(current.frequency, sizeof(current.frequency), frequency);
        copyLabel(current.id, sizeof(current.id), get("TGID", "TGID"));
        copyLabel(current.rssi, sizeof(current.rssi), get("Property", "Rssi"));
        const auto signal = get("Property", "Sig");
        current.signal = signal.size() == 1 && signal[0] >= '0' && signal[0] <= '5' ? signal[0] - '0' : 0;
        current.receiving = get("Property", "Mute") == "Unmute";
        return true;
    }

    void draw(bool visible, bool force) {
        if (!visible) {
            if (force) screen.fillRect(0, 32, 320, levelsY - 32, background);
            return;
        }
        if (force || strcmp(current.department, shown.department) != 0)
            drawBand("DEPARTMENT", current.department, departmentY, false);
        if (force || strcmp(current.channel, shown.channel) != 0 || current.receiving != shown.receiving)
            drawBand("CHANNEL", current.channel[0] ? current.channel : "Scanning...", departmentY + scannerBandHeight, current.receiving);

        if (force || strcmp(current.mode, shown.mode) != 0 || strcmp(current.protocol, shown.protocol) != 0 ||
            strcmp(current.rssi, shown.rssi) != 0 || current.signal != shown.signal || current.receiving != shown.receiving) {
            screen.fillRect(0, 32, 320, 22, background);
            screen.setTextColor(palette->accent, background);
            screen.drawString(current.mode, 12, 37, 2);
            char status[20];
            snprintf(status, sizeof(status), "%s%s", current.receiving ? "RX " : "", current.protocol);
            screen.setTextColor(current.receiving ? receive : palette->accent, background);
            screen.drawString(status, 130, 37, 2);
            screen.setTextColor(palette->accent, background);
            char level[20]{};
            if (current.rssi[0]) snprintf(level, sizeof(level), "%s dBm", current.rssi);
            screen.drawRightString(level, 260, 37, 2);
            for (unsigned bar = 0; bar < 5; ++bar) {
                const int height = 4 + bar * 2;
                screen.fillRect(270 + bar * 8, 49 - height, 5, height,
                                bar < current.signal ? palette->accent : palette->separator);
            }
        }
        if (force || strcmp(current.id, shown.id) != 0 || strcmp(current.frequency, shown.frequency) != 0) {
            screen.fillRect(0, frequencyY, 320, levelsY - frequencyY, background);
            screen.setTextColor(palette->accent, background);
            screen.drawString(current.frequency, 12, frequencyY, 2);
            screen.drawRightString(current.id, 308, frequencyY, 2);
        }
        shown = current;
    }

    void clear() { current = {}; shown = {}; }
    std::uint32_t updates() const { return updates_; }

private:
    static void drawBand(const char* label, const char* value, int y, bool active) {
        constexpr int textLeft = 14;
        constexpr int textWidth = 292;
        constexpr int textTop = 12;
        constexpr int textHeight = scannerBandHeight - textTop - 3;
        screen.fillRect(8, y, 304, scannerBandHeight, background);
        screen.drawFastHLine(8, y, 304, palette->separator);
        if (active) screen.fillRect(8, y + 2, 2, scannerBandHeight - 4, receive);
        screen.setTextColor(active ? receive : palette->secondary, background);
        screen.drawString(label, textLeft, y + 2, 1);

        constexpr const GFXfont* fonts[]{&FreeSansBold24pt7b, &FreeSansBold18pt7b, &FreeSansBold12pt7b};
        for (const auto* font : fonts) {
            int ascent = 0;
            int descent = 0;
            int advance = 0;
            int left = 0;
            int right = 0;
            for (const char* ch = value; *ch; ++ch) {
                const auto& glyph = font->glyph[*ch - font->first];
                if (glyph.width) {
                    ascent = max(ascent, -glyph.yOffset);
                    descent = max(descent, glyph.yOffset + glyph.height);
                    left = min(left, advance + glyph.xOffset);
                    right = max(right, advance + glyph.xOffset + glyph.width);
                }
                advance += glyph.xAdvance;
            }
            const int height = ascent + descent;
            if (right - left > textWidth || height > textHeight) continue;
            screen.setFreeFont(font);
            screen.setTextColor(palette->accent);
            screen.setTextDatum(L_BASELINE);
            screen.drawString(value, textLeft - left, y + textTop + (textHeight - height) / 2 + ascent);
            screen.setTextDatum(TL_DATUM);
            screen.setFreeFont();
            return;
        }

        constexpr int font = 2;
        String text(value);
        if (screen.textWidth(text, font) > textWidth) {
            while (text.length() && screen.textWidth(text + "...", font) > textWidth) text.remove(text.length() - 1);
            text += "...";
        }
        screen.setTextColor(palette->accent, background);
        screen.drawString(text, textLeft, y + textTop + (textHeight - screen.fontHeight(font)) / 2, font);
    }

    ScannerDisplay current;
    ScannerDisplay shown;
    std::uint32_t updates_ = 0;
};

DisplayFeed feed;
Monitor monitor(feed);

bool readTouch(int16_t& x, int16_t& y) {
#if defined(PROSCAN_CLASSIC_CYD)
    const TS_Point point = touch.getPoint();
    if (point.z < 350) return false;
    x = point.x;
    y = point.y;
#else
    if (screen.getTouchRawZ() < 350) return false;
    uint16_t rawX, rawY;
    screen.getTouchRaw(&rawX, &rawY);
    x = rawX;
    y = rawY;
#endif
    return true;
}

void calibrate() {
    TouchFit::Fit fit{};
    if (TouchCal::runInteractive(screen, readTouch, rotation, calibrated ? &touchFit : nullptr,
                                700, background, palette->accent, palette->secondary, fit) == TouchCal::Outcome::SAVED) {
        TouchCal::saveFit(fit);
        touchFit = fit;
        calibrated = true;
    }
    screen.fillScreen(background);
    controlsDirty = true;
}

void drawControls(LinkState state) {
    screen.fillRect(0, 0, 320, 32, background);
    screen.drawFastHLine(0, 31, 320, palette->separator);
    screen.drawFastVLine(70, 4, 23, palette->separator);
    screen.drawFastVLine(263, 4, 23, palette->separator);
    screen.setTextColor(palette->accent, background);
    screen.drawRoundRect(8, 3, 48, 25, 3, palette->separator);
    for (int x = -1; x <= 1; ++x) {
        for (int y = -1; y <= 1; ++y) {
            if (x || y) screen.fillRect(31 + x * 6, 14 + y * 6, 3, 3, palette->accent);
        }
    }
    screen.fillCircle(32, 15, 7, palette->accent);
    screen.fillCircle(32, 15, 3, background);
    const bool wifiConnected = state == LinkState::Connecting || state == LinkState::Monitor;
    const bool proscanConnected = state == LinkState::Monitor;
    String wifi = wifiConnected ? WiFi.SSID() : String(monitor.targetSsid());
    if (!wifi.length()) wifi = "Wi-Fi";
    wifi += ':';
    constexpr int wifiWidth = 105;
    if (screen.textWidth(wifi, 2) > wifiWidth) {
        wifi.remove(wifi.length() - 1);
        while (wifi.length() && screen.textWidth(wifi + "...:", 2) > wifiWidth) wifi.remove(wifi.length() - 1);
        wifi += "...:";
    }
    screen.drawString(wifi, 79, 8, 2);
    screen.fillCircle(86 + screen.textWidth(wifi, 2), 15, 3, wifiConnected ? TFT_GREEN : receive);
    screen.drawString("P:", 201, 8, 2);
    screen.fillCircle(222, 15, 3, proscanConnected ? TFT_GREEN : receive);
    screen.drawString("V:", 233, 8, 2);
#if defined(PROSCAN_VPN_PROBE)
    const bool vpnConnected = vpnProbeReady();
#else
    constexpr bool vpnConnected = false;
#endif
    screen.fillCircle(254, 15, 3, vpnConnected ? TFT_GREEN : receive);
    screen.drawRoundRect(267, 3, 49, 25, 3, palette->separator);
    screen.drawCentreString(monitor.profile() == 0 ? "Home" : "Away", 291, 8, 2);
    screen.fillRect(0, levelsY, 320, controlsY - levelsY, background);
    screen.setTextColor(palette->accent, background);
    char levels[64];
    snprintf(levels, sizeof(levels), "Volume %u%%   Brightness %u%%", mute ? 0u : volume,
             static_cast<unsigned>(brightness) * 100 / 255);
#if defined(PROSCAN_CLASSIC_CYD)
    if (bluetoothEnabled) strlcat(levels, bluetoothAudio::connected() ? "   BT Connected" : "   BT Seeking", sizeof(levels));
#endif
    screen.drawString(levels, 12, levelsY, 1);
    const char* labels[] = {"VOL -", mute ? "UNMUTE" : "MUTE", "VOL +", "Display"};
    for (int i = 0; i < controlsPerRow; ++i) {
        const uint16_t fill = i == 1 && mute ? receive : palette->accent;
        const int left = controlsX + i * controlWidth;
        screen.fillRoundRect(left, controlsY, controlWidth - 4, controlHeight - 2, 4, fill);
        screen.setTextColor(background, fill);
        screen.drawCentreString(labels[i], left + (controlWidth - 4) / 2, controlsY + 7, 2);
    }
}

void drawDisplayMenu() {
    screen.fillRect(0, 32, 320, levelsY - 32, background);
    constexpr const char* labels[] = {"Day", "Night", "Dim", "Bright", "Flip 180"};
    for (int i = 0; i < displayOptionCount; ++i) {
        const int left = displayMenuX + i * displayOptionWidth + 3;
        const int top = displayMenuY + 3;
        const bool selected = i == (palette == &dayPalette ? 0 : 1);
        const uint16_t fill = selected ? palette->secondary : palette->accent;
        screen.fillRoundRect(left, top, displayOptionWidth - 6, displayOptionHeight - 6, 5, fill);
        screen.setTextColor(background, fill);
        screen.drawCentreString(labels[i], left + (displayOptionWidth - 6) / 2, top + 16, 2);
    }
}

void drawMutedLogo(int x, int y) {
    uint16_t pixels[mutedSkullWidth];
    int col = 0;
    int row = 0;
    const bool swap = screen.getSwapBytes();
    screen.setSwapBytes(true);
    screen.startWrite();
    for (size_t run = 0; run < sizeof(mutedSkullRuns); run += 2) {
        const uint8_t shade = mutedSkullRuns[run + 1];
        const uint16_t color = screen.color565(shade, shade, shade);
        for (unsigned count = 0; count < mutedSkullRuns[run]; ++count) {
            pixels[col++] = color;
            if (col == mutedSkullWidth) {
                screen.pushImage(x, y + row++, mutedSkullWidth, 1, pixels);
                col = 0;
            }
        }
    }
    screen.endWrite();
    screen.setSwapBytes(swap);
}

void animateMutedSaver(uint32_t now, bool entering) {
    constexpr int maxX = 320 - mutedSkullWidth;
    constexpr int maxY = 240 - mutedSkullHeight;
    static int x = maxX / 2, y = maxY / 2;
    static int dx = 3, dy = 2;
    static uint32_t lastFrame = 0;
    if (entering) {
        screen.fillScreen(background);
    } else {
        if (now - lastFrame < 50) return;
        const int oldX = x, oldY = y;
        x = constrain(x + dx, 0, maxX);
        y = constrain(y + dy, 0, maxY);
        if (x == 0 || x == maxX) dx = -dx;
        if (y == 0 || y == maxY) dy = -dy;
        if (x > oldX) screen.fillRect(oldX, oldY, x - oldX, mutedSkullHeight, background);
        if (x < oldX) screen.fillRect(x + mutedSkullWidth, oldY, oldX - x, mutedSkullHeight, background);
        if (y > oldY) screen.fillRect(oldX, oldY, mutedSkullWidth, y - oldY, background);
        if (y < oldY) screen.fillRect(oldX, y + mutedSkullHeight, mutedSkullWidth, oldY - y, background);
    }
    lastFrame = now;
    drawMutedLogo(x, y);
}

constexpr int profileMenuX = 16;
constexpr int profileMenuY = 66;
constexpr int profileButtonY = 114;
constexpr int profileButtonWidth = 96;

void drawProfileMenu() {
    screen.fillRect(0, 32, 320, levelsY - 32, background);
    screen.drawRoundRect(profileMenuX, profileMenuY, 288, 92, 5, palette->separator);
    screen.setTextColor(palette->accent, background);
    screen.drawCentreString("Network profile", 160, 78, 2);
    constexpr const char* labels[]{"Auto", "Home", "Away"};
    for (unsigned i = 0; i < 3; ++i) {
        const int left = profileMenuX + i * profileButtonWidth;
        const bool selected = static_cast<unsigned>(monitor.selection()) == i;
        const uint16_t fill = selected ? palette->accent : background;
        screen.fillRoundRect(left + 5, profileButtonY, profileButtonWidth - 10, 30, 4, fill);
        screen.drawRoundRect(left + 5, profileButtonY, profileButtonWidth - 10, 30, 4, palette->accent);
        screen.setTextColor(selected ? background : palette->accent, fill);
        screen.drawCentreString(labels[i], left + profileButtonWidth / 2, profileButtonY + 7, 2);
    }
}

bool validHost(std::string_view host) {
    if (host.empty() || host.size() >= sizeof(vpnGateway)) return false;
    size_t labelLength = 0;
    char previous = '\0';
    for (char ch : host) {
        if (ch == '.') {
            if (!labelLength || previous == '-') return false;
            labelLength = 0;
        } else {
            const bool alphanumeric = (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
                                      (ch >= 'a' && ch <= 'z');
            if ((!alphanumeric && (ch != '-' || !labelLength)) || ++labelLength > 63) return false;
        }
        previous = ch;
    }
    return labelLength && previous != '-';
}

void setDisplayMode(bool dayMode) {
    const auto* next = dayMode ? &dayPalette : &nightPalette;
    if (palette == next) return;
    if (preferences.putBool("day_mode", dayMode) == 1) {
        palette = next;
        controlsDirty = true;
    } else {
        Serial.println("Display mode could not be saved");
    }
}

void flipDisplay() {
    const bool flipped = rotation == 1;
    if (preferences.putBool("display_flip", flipped) != 1) {
        Serial.println("Display rotation could not be saved");
        return;
    }
    rotation = flipped ? 3 : 1;
    screen.setRotation(rotation);
    screen.fillScreen(background);
    controlsDirty = true;
}

void showSettings(SettingsPage page) {
    settingsPage = page;
    screen.fillRect(0, 32, 320, 208, background);
    controlsDirty = true;
}

void settingsRow(int y, const char* label, String value, bool selectable = false) {
    screen.drawFastHLine(12, y + 28, 296, palette->separator);
    screen.setTextColor(palette->accent, background);
    screen.drawString(label, 13, y + 6, 2);
    if (selectable) screen.drawRightString(">", 306, y + 6, 2);
    const int right = selectable ? 289 : 306;
    const int width = right - 25 - screen.textWidth(label, 2);
    if (screen.textWidth(value, 2) > width) {
        while (value.length() && screen.textWidth(value + "...", 2) > width) value.remove(value.length() - 1);
        value += "...";
    }
    screen.setTextColor(palette->secondary, background);
    screen.drawRightString(value, right, y + 6, 2);
}

constexpr const char* keyboardRows[2][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm."},
    {"!@#$%^&*()", "_+=[]{}\\|/", "~`<>?,:;'\"", "- ."}
};
constexpr const char* editorTitles[]{"Wi-Fi name", "Wi-Fi password", "ProScan server", "VPN gateway", "VPN shared key", "Bluetooth receiver"};

bool isSecretField() {
    return editField == EditField::WifiPassword || editField == EditField::VpnKey;
}

void clearEditor() {
    mbedtls_platform_zeroize(editorValue, sizeof(editorValue));
    editorLength = 0;
}

void beginEdit(EditField field, const char* initial = "") {
    editorParent = settingsPage;
    editField = field;
    clearEditor();
    strlcpy(editorValue, initial, sizeof(editorValue));
    editorLength = strlen(editorValue);
    keyboardMode = 0;
    editorError = nullptr;
    showSettings(SettingsPage::Editor);
}

bool setServer(const char* server, Endpoint& endpoint);

bool validVpnServer(const Endpoint& endpoint) {
    IPAddress address;
    return address.fromString(endpoint.host);
}

bool saveProfile(unsigned index, const Endpoint& profile) {
    if (preferences.putBytes(profileKeys[index], &profile, sizeof(profile)) != sizeof(profile)) return false;
    profiles[index] = profile;
#if defined(PROSCAN_VPN_PROBE)
    if (index == 1) configureVpnTarget(profile.host, profile.port);
#endif
    monitor.configure(profiles[0], profiles[1]);
    controlsDirty = true;
    return true;
}

#if defined(PROSCAN_VPN_PROBE)
const char* saveVpnSetting(EditField field, const char* value, size_t length) {
    if (field == EditField::Gateway) {
        if (!validHost({value, length})) return "Enter a valid hostname or IPv4 address";
        if (!preferences.putString("vpn_host", value)) return "Could not save gateway";
        strlcpy(vpnGateway, value, sizeof(vpnGateway));
        configureVpnGateway(vpnGateway);
    } else {
        if (!length || length > 256) return "Shared key needs 1-256 characters";
        IkeAuthProbe key;
        const bool saved = key.setSecret({reinterpret_cast<const uint8_t*>(value), length}) &&
            preferences.putBytes("vpn_key_pad", key.pskPad, sizeof(key.pskPad)) == sizeof(key.pskPad);
        if (saved) configureVpnKeyPad(key.pskPad);
        key.clear();
        if (!saved) return "Could not save shared key";
    }
    if (monitor.profile() == 1) monitor.reconnect();
    controlsDirty = true;
    return nullptr;
}
#endif

#if defined(PROSCAN_CLASSIC_CYD)
const char* saveBluetoothReceiver(const char* name) {
    if (strlen(name) >= sizeof(bluetoothReceiver)) return "Name exceeds 64 bytes";
    if (!preferences.putString("bt_receiver", name) && name[0]) return "Could not save receiver";
    if (!name[0] && preferences.isKey("bt_receiver") && !preferences.remove("bt_receiver"))
        return "Could not clear receiver";
    if (preferences.putBool("bt_find_new", true) != 1) return "Could not reset receiver selection";
    return nullptr;
}

void restartAudio() {
    Serial.flush();
    ESP.restart();
}
#endif

const char* saveEditor() {
#if defined(PROSCAN_CLASSIC_CYD)
    if (editField == EditField::BluetoothReceiver) {
        if (const char* error = saveBluetoothReceiver(editorValue)) return error;
        restartAudio();
        return nullptr;
    }
#endif
    const unsigned index = editorParent == SettingsPage::Away ? 1 : 0;
    if (editField == EditField::Ssid || editField == EditField::WifiPassword || editField == EditField::Server) {
        Endpoint updated = profiles[index];
        if (editField == EditField::Ssid) {
            if (!editorLength || editorLength >= sizeof(updated.ssid)) return "SSID needs 1-32 characters";
            strlcpy(updated.ssid, editorValue, sizeof(updated.ssid));
        } else if (editField == EditField::WifiPassword) {
            if (editorLength >= sizeof(updated.password)) return "Password exceeds 64 characters";
            strlcpy(updated.password, editorValue, sizeof(updated.password));
        } else {
            if (!setServer(editorValue, updated)) return "Use hostname:port or IPv4:port";
            if (index == 1 && awayVpnEnabled && !validVpnServer(updated)) return "VPN ProScan server needs an IPv4 address";
        }
        const bool saved = saveProfile(index, updated);
        mbedtls_platform_zeroize(updated.password, sizeof(updated.password));
        return saved ? nullptr : "Could not save profile";
    }
#if defined(PROSCAN_VPN_PROBE)
    return saveVpnSetting(editField, editorValue, editorLength);
#else
    return "VPN unavailable";
#endif
}

void drawSettings() {
    screen.fillRect(0, 32, 320, 208, background);
    const char* title = settingsPage == SettingsPage::Root ? "Settings" :
        settingsPage == SettingsPage::Audio ? "Audio" :
        settingsPage == SettingsPage::Network ? "Network" : settingsPage == SettingsPage::Home ? "Home network" :
        settingsPage == SettingsPage::Away ? "Away network" : settingsPage == SettingsPage::Proposals ? "VPN proposals" :
        editorTitles[static_cast<unsigned>(editField)];
    screen.setTextColor(palette->accent, background);
    screen.drawString("< Back", 12, 37, 2);
    screen.drawCentreString(title, settingsPage == SettingsPage::Away ? 151 : 174, 37, 2);
    screen.drawFastHLine(12, 57, 296, palette->separator);
    if (settingsPage == SettingsPage::Root) {
        settingsRow(63, "Network", "", true);
        settingsRow(displayModeRowY, "Display mode",
                    palette == &dayPalette ? "Day (tap to switch)" : "Night (tap to switch)");
        settingsRow(displayRotationRowY, "Display rotation", rotation == 3 ? "180 degrees" : "0 degrees");
#if defined(PROSCAN_CLASSIC_CYD)
        settingsRow(audioSettingsRowY, "Audio", "", true);
    } else if (settingsPage == SettingsPage::Audio) {
        settingsRow(63, "Output", bluetoothEnabled ? "Bluetooth" : "Speaker");
        settingsRow(95, "Bluetooth receiver", bluetoothReceiver[0] ? bluetoothReceiver : "Chevrolet auto", true);
        settingsRow(127, "Bluetooth status", bluetoothRecovered ? "Paused after reset" : !bluetoothEnabled ? "Off" :
                    bluetoothAudio::connected() ? "Connected" : "Seeking receiver");
        screen.setTextColor(palette->secondary, background);
        screen.drawString("Put the truck radio in pairing mode.", 13, 165, 2);
        screen.drawString("Saving audio options restarts the board.", 13, 185, 2);
#endif
    } else if (settingsPage == SettingsPage::Network) {
        settingsRow(63, "Home", profiles[0].ssid, true);
        settingsRow(95, "Away", profiles[1].ssid, true);
        if (monitor.state() == LinkState::Setup) {
            screen.setTextColor(palette->secondary, background);
            screen.drawString("Set Wi-Fi and ProScan to connect.", 13, 136, 2);
        }
    } else if (settingsPage == SettingsPage::Proposals) {
        settingsRow(60, "IKE_SA_INIT", "Phase 1");
        settingsRow(89, "Encryption", "AES-128-GCM-16");
        settingsRow(118, "PRF / DH", "HMAC-SHA-256 / ECP-384 (20)");
        settingsRow(147, "Initial Child SA", "Phase 2 (IKE_AUTH)");
        settingsRow(176, "ESP encryption", "AES-128-GCM-16");
        settingsRow(205, "Separate DH / ESN", "None / Off");
    } else if (settingsPage == SettingsPage::Editor) {
        String shown;
        if (isSecretField()) {
            for (size_t i = 0; i < min(editorLength, size_t{32}); ++i) shown += '*';
        } else {
            shown = editorValue;
        }
        while (shown.length() && screen.textWidth(shown, 2) > 286) shown.remove(0, 1);
        screen.drawString(shown, 13, 61, 2);
        if (editorError) {
            screen.setTextColor(receive, background);
            screen.drawString(editorError, 13, 81, 1);
        }
        for (int row = 0; row < 4; ++row) {
            const char* keys = keyboardRows[keyboardMode == 2][row];
            for (int col = 0; keys[col]; ++col) {
                const int x = 10 + col * 30;
                const int y = 94 + row * 27;
                screen.drawRoundRect(x, y, 28, 25, 3, palette->separator);
                const char key = keys[col];
                const char label[]{keyboardMode == 1 && key >= 'a' && key <= 'z' ? char(key - 'a' + 'A') : key, '\0'};
                screen.setTextColor(palette->accent, background);
                screen.drawCentreString(label, x + 14, y + 4, 2);
            }
        }
        const char* buttons[]{keyboardMode == 0 ? "ABC" : keyboardMode == 1 ? "!#?" : "abc", "Space", "Delete", "Save"};
        for (int i = 0; i < 4; ++i) {
            const int left = 10 + i * 75;
            if (i == 3) screen.fillRoundRect(left, 202, 72, 30, 3, palette->accent);
            else screen.drawRoundRect(left, 202, 72, 30, 3, palette->separator);
            screen.setTextColor(i == 3 ? background : palette->accent, i == 3 ? palette->accent : background);
            screen.drawCentreString(buttons[i], left + 36, 209, 2);
        }
    } else {
        const auto& profile = profiles[settingsPage == SettingsPage::Home ? 0 : 1];
        settingsRow(61, "SSID", profile.ssid[0] ? profile.ssid : "Not configured", true);
        settingsRow(90, "Wi-Fi password", profile.password[0] ? "Configured" : "Open network", true);
        settingsRow(119, "ProScan", profile.host[0] ? String(profile.host) + ':' + profile.port : String("Not configured"), true);
        if (settingsPage != SettingsPage::Away) return;
#if defined(PROSCAN_VPN_PROBE)
        settingsRow(148, "VPN", awayVpnEnabled ? "Enabled" : "Disabled", true);
        if (awayVpnEnabled) {
            screen.drawRoundRect(225, 34, 83, 21, 3, palette->separator);
            screen.setTextColor(palette->accent, background);
            screen.drawCentreString("Proposals", 266, 36, 2);
            settingsRow(177, "Gateway", vpnGateway, true);
            settingsRow(206, "IKEv2 shared key", vpnKeyConfigured() ? "Configured" : "Not configured", true);
        }
#else
        settingsRow(148, "VPN", "Unavailable");
#endif
    }
}

void handleSettingsTouch(float x, float y) {
    if ((x < 70 && y >= 0 && y < 32) || (x < 76 && y >= 32 && y < 58)) {
        const auto previous = settingsPage == SettingsPage::Root ? SettingsPage::Closed :
            (settingsPage == SettingsPage::Network || settingsPage == SettingsPage::Audio) ? SettingsPage::Root :
            settingsPage == SettingsPage::Editor ? editorParent :
            settingsPage == SettingsPage::Proposals ? SettingsPage::Away : SettingsPage::Network;
        clearEditor();
        showSettings(previous);
        return;
    }
    if (x < 10 || x >= 310) return;
    if (settingsPage == SettingsPage::Proposals) return;
    if (settingsPage == SettingsPage::Away && awayVpnEnabled && x >= 225 && y >= 34 && y < 56) {
#if defined(PROSCAN_VPN_PROBE)
        showSettings(SettingsPage::Proposals);
#endif
        return;
    }
    if (settingsPage == SettingsPage::Editor) {
        if (y < 94 || y >= 232) return;
        editorError = nullptr;
        char key = '\0';
        if (y >= 202) {
            switch ((static_cast<int>(x) - 10) / 75) {
                case 0: keyboardMode = (keyboardMode + 1) % 3; break;
                case 1: key = ' '; break;
                case 2: if (editorLength) editorValue[--editorLength] = '\0'; break;
                case 3:
                    editorError = saveEditor();
                    if (!editorError) { clearEditor(); showSettings(editorParent); }
                    break;
            }
        } else {
            const int row = (static_cast<int>(y) - 94) / 27;
            const auto col = static_cast<size_t>((static_cast<int>(x) - 10) / 30);
            const char* keys = keyboardRows[keyboardMode == 2][row];
            if (col < strlen(keys)) {
                key = keys[col];
                if (keyboardMode == 1 && key >= 'a' && key <= 'z') key = key - 'a' + 'A';
            }
        }
        if (key && editorLength + 1 < sizeof(editorValue)) {
            editorValue[editorLength++] = key;
            editorValue[editorLength] = '\0';
        }
        controlsDirty = true;
        return;
    }
    if (settingsPage == SettingsPage::Root) {
        if (y >= 63 && y < 92) {
            showSettings(SettingsPage::Network);
        } else if (x >= 12 && x < 308 && y >= displayModeRowY && y < displayModeRowY + 29) {
            setDisplayMode(palette == &nightPalette);
        } else if (x >= 12 && x < 308 && y >= displayRotationRowY && y < displayRotationRowY + 29) {
            flipDisplay();
#if defined(PROSCAN_CLASSIC_CYD)
        } else if (y >= audioSettingsRowY && y < audioSettingsRowY + 29) {
            showSettings(SettingsPage::Audio);
#endif
        }
        return;
    }
#if defined(PROSCAN_CLASSIC_CYD)
    if (settingsPage == SettingsPage::Audio) {
        if (y >= 63 && y < 92 && preferences.putBool("bt_audio", !bluetoothEnabled) == 1) restartAudio();
        if (y >= 95 && y < 124) beginEdit(EditField::BluetoothReceiver, bluetoothReceiver);
        return;
    }
#endif
    if (settingsPage == SettingsPage::Network) {
        if (y >= 63 && y < 124) showSettings(y < 95 ? SettingsPage::Home : SettingsPage::Away);
        return;
    }
    if (y < 61 || y >= 235) return;
    const auto& profile = profiles[settingsPage == SettingsPage::Home ? 0 : 1];
    const int row = (static_cast<int>(y) - 61) / 29;
    if (row == 0) beginEdit(EditField::Ssid, profile.ssid);
    else if (row == 1) beginEdit(EditField::WifiPassword);
    else if (row == 2) {
        char endpoint[sizeof(profile.host) + 7]{};
        if (profile.host[0]) snprintf(endpoint, sizeof(endpoint), "%s:%u", profile.host, static_cast<unsigned>(profile.port));
        beginEdit(EditField::Server, endpoint);
        if (!profile.host[0]) editorError = "Enter server address and port, e.g. 192.168.1.10:5000";
    }
#if defined(PROSCAN_VPN_PROBE)
    else if (settingsPage == SettingsPage::Away && row == 3) {
        const bool enabled = !awayVpnEnabled;
        if (enabled && !validVpnServer(profile)) {
            char endpoint[sizeof(profile.host) + 7];
            snprintf(endpoint, sizeof(endpoint), "%s:%u", profile.host, static_cast<unsigned>(profile.port));
            beginEdit(EditField::Server, endpoint);
            editorError = "Set an IPv4 ProScan address before enabling VPN";
            return;
        }
        if (preferences.putBool("away_vpn", enabled) != 1) return;
        awayVpnEnabled = enabled;
        if (!enabled) pollVpnProbe(false);
        monitor.setAwayVpn(enabled);
        controlsDirty = true;
    } else if (settingsPage == SettingsPage::Away && awayVpnEnabled) {
        if (row == 4) beginEdit(EditField::Gateway, vpnGateway);
        if (row == 5) beginEdit(EditField::VpnKey);
    }
#endif
}

void pollTouch() {
    static bool pressed = false;
    if (!calibrated) return;
    int16_t a, b;
    if (!readTouch(a, b)) {
        pressed = false;
        return;
    }
    if (pressed) return;
    pressed = true;
    if (mute) {
        mutedWakeUntil = millis() + 6000;
        if (mutedSaverVisible) {
            controlsDirty = true;
            return;
        }
    }
    float x, y;
    TouchFit::toScreen(touchFit, a, b, rotation, x, y);
    if (settingsPage != SettingsPage::Closed) {
        handleSettingsTouch(x, y);
        return;
    }
    if (profileMenuOpen) {
        if (y >= profileButtonY && y < profileButtonY + 30 &&
            x >= profileMenuX && x < profileMenuX + 3 * profileButtonWidth) {
            const unsigned item = (static_cast<int>(x) - profileMenuX) / profileButtonWidth;
            monitor.selectProfile(static_cast<ProfileSelection>(item));
        }
        profileMenuOpen = false;
        screen.fillRect(0, 32, 320, levelsY - 32, background);
        controlsDirty = true;
        return;
    }
    if (displayMenuOpen) {
        if (x >= displayMenuX && x < displayMenuX + displayOptionCount * displayOptionWidth &&
            y >= displayMenuY && y < displayMenuY + displayOptionHeight) {
            const int option = (static_cast<int>(x) - displayMenuX) / displayOptionWidth;
            if (option < 2) {
                setDisplayMode(option == 0);
            } else if (option == 4) {
                flipDisplay();
            } else {
                const int step = option == 2 ? -25 : 25;
                brightness = constrain(brightness + step, 20, 255);
                ledcWrite(TFT_BL, brightness);
                preferences.putUChar("brightness", brightness);
                controlsDirty = true;
            }
        } else {
            displayMenuOpen = false;
            screen.fillRect(0, 32, 320, levelsY - 32, background);
            controlsDirty = true;
        }
        return;
    }
    if (x >= 263 && x < 320 && y >= 0 && y < 32) {
        profileMenuOpen = true;
        controlsDirty = true;
        return;
    }
    if (x >= 0 && x < 70 && y >= 0 && y < 32) {
        showSettings(SettingsPage::Root);
        return;
    }
    if (x < controlsX || x >= controlsX + controlsPerRow * controlWidth ||
        y < controlsY || y >= controlsY + controlHeight) return;
    const int column = (static_cast<int>(x) - controlsX) / controlWidth;
    switch (column) {
        case 0: volume = max(0, volume - 10); preferences.putUChar("volume", volume); break;
        case 1:
            mute = !mute;
            mutedWakeUntil = 0;
            preferences.putBool("mute", mute);
            screen.fillRect(0, 32, 320, levelsY - 32, background);
            break;
        case 2: volume = min(100, volume + 10); preferences.putUChar("volume", volume); break;
        case 3: displayMenuOpen = true; break;
    }
    controlsDirty = true;
}

bool setServer(const char* server, Endpoint& endpoint) {
    const char* colon = strchr(server, ':');
    if (!colon || colon == server || static_cast<size_t>(colon - server) >= sizeof(endpoint.host) || !colon[1]) return false;
    if (!validHost({server, static_cast<size_t>(colon - server)})) return false;
    unsigned port = 0;
    for (const char* digit = colon + 1; *digit; ++digit) {
        if (*digit < '0' || *digit > '9') return false;
        port = port * 10 + (*digit - '0');
        if (port > 65535) return false;
    }
    if (!port) return false;
    const size_t length = colon - server;
    memcpy(endpoint.host, server, length);
    endpoint.host[length] = '\0';
    endpoint.port = port;
    return true;
}

void command(char* line) {
#if defined(PROSCAN_CLASSIC_CYD)
    if (strcmp(line, "bt on") == 0 || strcmp(line, "bt off") == 0) {
        const bool enabled = strcmp(line, "bt on") == 0;
        if (preferences.putBool("bt_audio", enabled) != 1) {
            Serial.println("Could not save Bluetooth mode");
            return;
        }
        Serial.println("Audio output saved; restarting");
        restartAudio();
        return;
    }
    if (strncmp(line, "bt-device ", 10) == 0) {
        if (const char* error = saveBluetoothReceiver(line + 10)) {
            Serial.println(error);
            return;
        }
        Serial.println("Bluetooth receiver saved; restarting");
        restartAudio();
        return;
    }
    if (strcmp(line, "resources") == 0) {
        Serial.printf("Resources heap=%lu largest=%lu loop_stack=%lu\n",
                      static_cast<unsigned long>(ESP.getFreeHeap()),
                      static_cast<unsigned long>(ESP.getMaxAllocHeap()),
                      static_cast<unsigned long>(uxTaskGetStackHighWaterMark(nullptr)));
        return;
    }
    if (strcmp(line, "bt-status") == 0) {
        Serial.println(bluetoothRecovered ? "Bluetooth paused after reset" : !bluetoothEnabled ? "Bluetooth off" :
            bluetoothAudio::connected() ? "Bluetooth connected" : "Bluetooth seeking receiver");
        return;
    }
#endif
#if defined(PROSCAN_VPN_PROBE)
    if (strncmp(line, "vpn-gateway ", 12) == 0 || strncmp(line, "vpn-key ", 8) == 0) {
        const bool gateway = line[4] == 'g';
        const char* value = line + (gateway ? 12 : 8);
        const char* error = saveVpnSetting(gateway ? EditField::Gateway : EditField::VpnKey, value, strlen(value));
        Serial.println(error ? error : "VPN setting saved");
        return;
    }
    if (strcmp(line, "vpn-probe") == 0) {
        proscan::startVpnProbe();
        return;
    }
    if (strncmp(line, "vpn-auth ", 9) == 0) {
        proscan::startVpnAuthProbe(line + 9);
        return;
    }
#endif
    if (strcmp(line, "use auto") == 0 || strcmp(line, "use home") == 0 || strcmp(line, "use away") == 0) {
        const std::string_view name(line + 4);
        const auto choice = name == "home" ? ProfileSelection::Home :
            (name == "away" ? ProfileSelection::Away : ProfileSelection::Auto);
        monitor.selectProfile(choice);
        controlsDirty = true;
        Serial.println("Network profile selection applied");
        return;
    }
    if (strcmp(line, "profile home") == 0 || strcmp(line, "profile away") == 0) {
        editProfile = strcmp(line + 8, "away") == 0;
        pending = profiles[editProfile];
        Serial.printf("Editing %s profile\n", profileKeys[editProfile]);
        return;
    }
    if (strncmp(line, "ssid ", 5) == 0 && strlen(line + 5) < sizeof(pending.ssid)) {
        strlcpy(pending.ssid, line + 5, sizeof(pending.ssid));
    } else if (strncmp(line, "password ", 9) == 0 && strlen(line + 9) < sizeof(pending.password)) {
        strlcpy(pending.password, line + 9, sizeof(pending.password));
    } else if (strncmp(line, "server ", 7) == 0) {
        if (!setServer(line + 7, pending)) {
            Serial.println("Use server hostname:port or IPv4:port");
            return;
        }
    } else if (strcmp(line, "save") == 0) {
        if (!saveProfile(editProfile, pending)) {
            Serial.println("Settings could not be saved");
            return;
        }
        Serial.println("Settings saved");
        return;
    } else if (strcmp(line, "calibrate") == 0) {
        calibrate();
        return;
    } else if (strcmp(line, "status") == 0) {
        Serial.printf("Status link=%u display_updates=%lu speaker=%s pcm_samples=%lu\n",
                      static_cast<unsigned>(monitor.state()), static_cast<unsigned long>(feed.updates()),
                      speaker.ready() ? "ready" : "failed", static_cast<unsigned long>(speaker.samplesSubmitted()));
        return;
    } else if (strcmp(line, "profiles") == 0) {
        for (unsigned i = 0; i < 2; ++i) {
            Serial.printf("%s %s:%u Wi-Fi %s\n", profileKeys[i], profiles[i].host,
                          static_cast<unsigned>(profiles[i].port), profiles[i].ssid[0] ? "configured" : "pending");
        }
        return;
    } else if (strcmp(line, "reconnect") == 0) {
        monitor.reconnect();
        Serial.println("Reconnecting to ProScan");
        return;
    } else {
#if defined(PROSCAN_VPN_PROBE)
        Serial.println("VPN settings: vpn-gateway HOST, vpn-key KEY");
#endif
        Serial.println("Commands: use auto|home|away, profile home|away, profiles, ssid NAME, password VALUE, server HOST:PORT, save, calibrate, status, reconnect");
        return;
    }
    Serial.println("Staged. Use save to apply.");
}

void pollSerial() {
    static char line[268];
    static size_t used = 0;
    static bool overflow = false;
    while (Serial.available() > 0) {
        const char ch = static_cast<char>(Serial.read());
        if (ch == '\r' || ch == '\n') {
            if (overflow) Serial.println("Command too long");
            else if (used) { line[used] = '\0'; command(line); }
            memset(line, 0, sizeof(line));
            used = 0;
            overflow = false;
        } else if (used < sizeof(line) - 1 && static_cast<unsigned char>(ch) >= 32) {
            line[used++] = ch;
        } else {
            overflow = true;
        }
    }
}

}  // namespace

void setup() {
    Serial.setRxBufferSize(512);
    Serial.begin(115200);
    preferences.begin("proscan", false);
    strlcpy(profiles[0].host, PROSCAN_HOME_HOST, sizeof(profiles[0].host));
    strlcpy(profiles[1].host, PROSCAN_AWAY_HOST, sizeof(profiles[1].host));
#if defined(PROSCAN_VPN_PROBE)
    awayVpnEnabled = preferences.getBool("away_vpn", true);
    const String savedGateway = preferences.getString("vpn_host", vpnGateway);
    if (validHost({savedGateway.c_str(), savedGateway.length()})) {
        strlcpy(vpnGateway, savedGateway.c_str(), sizeof(vpnGateway));
        configureVpnGateway(vpnGateway);
    }
#endif
    struct LegacyEndpoint {
        char ssid[33];
        char password[65];
        std::uint8_t address[4];
        std::uint16_t port;
    } legacy{};
    if (preferences.getBytesLength("home") != sizeof(Endpoint) &&
        preferences.getBytesLength("endpoint") == sizeof(legacy) &&
        preferences.getBytes("endpoint", &legacy, sizeof(legacy)) == sizeof(legacy)) {
        auto& home = profiles[0];
        memcpy(home.ssid, legacy.ssid, sizeof(home.ssid));
        memcpy(home.password, legacy.password, sizeof(home.password));
        snprintf(home.host, sizeof(home.host), "%u.%u.%u.%u", legacy.address[0], legacy.address[1],
                 legacy.address[2], legacy.address[3]);
        home.port = legacy.port;
    }
    for (unsigned i = 0; i < 2; ++i) {
        auto& profile = profiles[i];
        if (preferences.getBytesLength(profileKeys[i]) == sizeof(profile))
            preferences.getBytes(profileKeys[i], &profile, sizeof(profile));
        profile.ssid[sizeof(profile.ssid) - 1] = '\0';
        profile.password[sizeof(profile.password) - 1] = '\0';
        profile.host[sizeof(profile.host) - 1] = '\0';
    }
    pending = profiles[0];
#if defined(PROSCAN_VPN_PROBE)
    configureVpnTarget(profiles[1].host, profiles[1].port);
    uint8_t savedPad[32]{};
    if (preferences.getBytesLength("vpn_key_pad") == sizeof(savedPad) &&
        preferences.getBytes("vpn_key_pad", savedPad, sizeof(savedPad)) == sizeof(savedPad)) {
        configureVpnKeyPad(savedPad);
    }
    mbedtls_platform_zeroize(savedPad, sizeof(savedPad));
#endif
    palette = preferences.getBool("day_mode", false) ? &dayPalette : &nightPalette;
    rotation = preferences.getBool("display_flip", false) ? 3 : 1;
    brightness = preferences.getUChar("brightness", brightness);
    volume = preferences.getUChar("volume", volume);
    mute = preferences.getBool("mute", mute);
#if defined(PROSCAN_CLASSIC_CYD)
    touchBus.begin(25, 39, 32, touchChipSelect);
    touch.begin(touchBus);
    touch.setRotation(0);
#else
    pinMode(10, OUTPUT);
    digitalWrite(10, HIGH);
#endif
    screen.init();
    screen.setRotation(rotation);
    ledcAttach(TFT_BL, 5000, 8);
    ledcWrite(TFT_BL, brightness);
    screen.fillScreen(background);
#if defined(PROSCAN_CLASSIC_CYD)
    bluetoothEnabled = preferences.getBool("bt_audio", true);
    const auto resetReason = esp_reset_reason();
    bluetoothRecovered = bluetoothEnabled && bluetoothBootMarker == bluetoothMarker &&
        (resetReason == ESP_RST_PANIC || resetReason == ESP_RST_INT_WDT ||
         resetReason == ESP_RST_TASK_WDT || resetReason == ESP_RST_WDT);
    if (bluetoothRecovered) {
        bluetoothEnabled = false;
        Serial.println("Bluetooth paused after crash; speaker output restored");
    }
    bluetoothBootMarker = bluetoothEnabled ? bluetoothMarker : 0;
    preferences.getString("bt_receiver").toCharArray(bluetoothReceiver, sizeof(bluetoothReceiver));
    if (bluetoothEnabled) {
        const bool findNew = preferences.getBool("bt_find_new", false);
        bluetoothAudio::begin(bluetoothReceiver, findNew);
        if (findNew) preferences.remove("bt_find_new");
        speaker.reset();
    } else if (!speaker.begin()) {
        Serial.println("Speaker initialization failed");
    }
#else
    if (!speaker.begin()) Serial.println("Speaker initialization failed");
#endif
    calibrated = TouchCal::loadFit(touchFit);
    if (!calibrated) calibrate();
    WiFi.persistent(false);
    WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
        Serial.printf("Wi-Fi disconnect reason: %u\n", static_cast<unsigned>(info.wifi_sta_disconnected.reason));
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    const bool wifiStarted = WiFi.mode(WIFI_STA);
    if (!wifiStarted) Serial.println("Wi-Fi initialization failed");
    WiFi.setAutoReconnect(false);
    monitor.configure(profiles[0], profiles[1]);
    monitor.setAwayVpn(awayVpnEnabled);
    if (monitor.state() == LinkState::Setup) showSettings(SettingsPage::Network);
    Serial.println("bruss.ProScan.Remote ready. Type help for setup commands.");
}

void loop() {
    static LinkState previous = LinkState::Setup;
    static unsigned previousProfile = 0;
    pollSerial();
    monitor.poll();
#if defined(PROSCAN_VPN_PROBE)
    proscan::pollVpnProbe(monitor.profile() == 1 && awayVpnEnabled);
#endif
    pollTouch();
    const auto state = monitor.state();
    const unsigned profile = monitor.profile();
    bool redraw = controlsDirty || state != previous || profile != previousProfile;
    previousProfile = profile;
#if defined(PROSCAN_CLASSIC_CYD)
    static bool previousBluetooth = false;
    const bool bluetoothConnected = bluetoothAudio::connected();
    redraw |= bluetoothConnected != previousBluetooth;
    previousBluetooth = bluetoothConnected;
#endif
#if defined(PROSCAN_VPN_PROBE)
    static bool previouslyVpnReady = false;
    const bool vpnReady = vpnProbeReady();
    redraw |= vpnReady != previouslyVpnReady;
    previouslyVpnReady = vpnReady;
#endif
    if (state != previous) {
        Serial.printf("Link state: %u\n", static_cast<unsigned>(state));
        if (state != LinkState::Monitor) {
            feed.clear();
            speaker.reset();
        }
    }
    speaker.poll(volume, mute);
    const uint32_t now = millis();
    const bool showSaver = mute && settingsPage == SettingsPage::Closed && !profileMenuOpen && !displayMenuOpen &&
        (mutedWakeUntil == 0 || static_cast<int32_t>(now - mutedWakeUntil) >= 0);
    if (showSaver) {
        animateMutedSaver(now, !mutedSaverVisible);
    } else {
        if (mutedSaverVisible) {
            screen.fillScreen(background);
            redraw = true;
        }
        if (redraw) drawControls(state);
        if (settingsPage != SettingsPage::Closed) {
            if (redraw) drawSettings();
        } else if (profileMenuOpen) {
            if (redraw) drawProfileMenu();
        } else if (displayMenuOpen) {
            if (redraw) drawDisplayMenu();
        } else {
            feed.draw(!mute && state == LinkState::Monitor, redraw);
        }
    }
    mutedSaverVisible = showSaver;
    controlsDirty = false;
    previous = state;
    delay(2);
}
