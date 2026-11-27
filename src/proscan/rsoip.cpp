#include "rsoip.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace proscan {
namespace {

bool decimal(std::string_view digits, std::uint32_t& result) {
    std::uint32_t value = 0;
    if (digits.empty()) return false;
    for (char digit : digits) {
        if (digit < '0' || digit > '9') return false;
        const unsigned next = digit - '0';
        if (value > (std::numeric_limits<std::uint32_t>::max() - next) / 10) return false;
        value = value * 10 + next;
    }
    result = value;
    return true;
}

}  // namespace

void FrameParser::reset() {
    used_ = 0;
    expected_ = 0;
    preambleBreaks_ = 0;
    beginning_ = true;
    inPreamble_ = false;
    failed_ = false;
}

bool FrameParser::feed(std::string_view bytes, FrameSink& sink) {
    if (failed_) return false;
    while (!bytes.empty()) {
        if (beginning_) {
            inPreamble_ = bytes.front() == 'H';
            beginning_ = false;
        }
        if (inPreamble_) {
            buffer_[used_++] = bytes.front();
            bytes.remove_prefix(1);
            const std::string_view prefix(buffer_.data(), used_);
            if (prefix.ends_with("\r\n\r\n") && ++preambleBreaks_ == 2) {
                if (!prefix.starts_with("HTTP/1.0 200 OK\r\n\r\nUser-Agent: ProScan ")) {
                    failed_ = true;
                    break;
                }
                used_ = 0;
                inPreamble_ = false;
            } else if (used_ == maxPreambleSize) {
                failed_ = true;
                break;
            }
            continue;
        }

        const std::size_t target = expected_ ? expected_ : headerSize;
        const std::size_t count = std::min(target - used_, bytes.size());
        std::memcpy(buffer_.data() + used_, bytes.data(), count);
        used_ += count;
        bytes.remove_prefix(count);
        if (used_ != target) continue;

        if (!expected_) {
            const std::string_view header(buffer_.data(), headerSize);
            const bool isData = header.starts_with("STARTDAT ");
            std::uint32_t length = 0;
            if ((!isData && !header.starts_with("STARTAUD ")) || header.back() != ' ' ||
                !decimal(header.substr(9, 5), length) ||
                length < headerSize + trailerSize || length > maxFrameSize) {
                failed_ = true;
                break;
            }
            kind_ = isData ? FrameKind::Data : FrameKind::Audio;
            expected_ = length;
            continue;
        }

        const std::string_view frame(buffer_.data(), expected_);
        const auto trailer = kind_ == FrameKind::Data ? " ENDDAT" : " ENDAUD";
        if (!frame.ends_with(trailer) ||
            !sink.onFrame({kind_, frame.substr(headerSize, expected_ - headerSize - trailerSize)})) {
            failed_ = true;
            break;
        }
        expected_ = 0;
        used_ = 0;
    }
    return !failed_;
}

bool parseAudio(std::string_view payload, AudioChunk& chunk) {
    const auto separator = payload.find(' ');
    std::uint32_t counter = 0;
    if (separator == std::string_view::npos || !decimal(payload.substr(0, separator), counter)) {
        return false;
    }
    chunk = {counter, payload.substr(separator + 1)};
    return true;
}

bool isSds200MonitorReply(std::string_view payload) {
    if (!payload.starts_with("PS01,SDS200,")) return false;
    bool monitor = false;
    bool mp3 = false;
    payload.remove_prefix(sizeof("PS01,SDS200,") - 1);
    while (!payload.empty()) {
        const auto comma = payload.find(',');
        const auto field = payload.substr(0, comma);
        monitor |= field == "DLUL=0";
        mp3 |= field == "AUDIO=2";
        if (comma == std::string_view::npos) break;
        payload.remove_prefix(comma + 1);
    }
    return monitor && mp3;
}

bool parseScannerUpdate(std::string_view payload, ScannerUpdate& update) {
    constexpr std::string_view prefix = "PS30 START\r";
    if (!payload.starts_with(prefix)) return false;
    payload.remove_prefix(prefix.size());
    ScannerUpdate parsed{};
    while (!payload.empty()) {
        constexpr std::string_view xmlMarker = "GSI,<XML>,\r";
        if (payload.starts_with(xmlMarker)) {
            auto xml = payload.substr(xmlMarker.size());
            constexpr std::string_view xmlEnd = "</ScannerInfo>";
            const auto end = xml.find(xmlEnd);
            if (end == std::string_view::npos) return false;
            parsed.xml = xml.substr(0, end + xmlEnd.size());
            break;
        }

        const auto separator = payload.find('\r');
        if (separator == std::string_view::npos) break;
        const auto line = payload.substr(0, separator);
        if (line.starts_with("STS,")) parsed.display = line.substr(4);
        if (line.starts_with("GLG,")) parsed.activity = line.substr(4);
        payload.remove_prefix(separator + 1);
    }
    if (parsed.display.empty() || parsed.xml.empty()) return false;
    update = parsed;
    return true;
}

std::string_view scannerAttribute(std::string_view xml, std::string_view element,
                                  std::string_view attribute) {
    while (true) {
        const auto open = xml.find('<');
        if (open == std::string_view::npos) return {};
        xml.remove_prefix(open + 1);
        if (xml.starts_with(element) && xml.size() > element.size() &&
            xml[element.size()] == ' ') break;
    }
    xml.remove_prefix(element.size() + 1);
    while (!xml.empty() && xml.front() != '/' && xml.front() != '>') {
        const auto equals = xml.find('=');
        if (equals == std::string_view::npos || equals + 1 >= xml.size() || xml[equals + 1] != '"') return {};
        const auto name = xml.substr(0, equals);
        xml.remove_prefix(equals + 2);
        const auto close = xml.find('"');
        if (close == std::string_view::npos) return {};
        if (name == attribute) return xml.substr(0, close);
        xml.remove_prefix(close + 1);
        while (!xml.empty() && xml.front() == ' ') xml.remove_prefix(1);
    }
    return {};
}

}  // namespace proscan
