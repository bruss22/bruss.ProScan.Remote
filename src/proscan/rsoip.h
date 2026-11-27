#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace proscan {

inline constexpr std::string_view monitorHandshake =
    "STARTDAT 00050 PS17,VERSION=24.15,PASSWORD= ENDDAT";
static_assert(monitorHandshake.size() == 50);

enum class FrameKind { Data, Audio };

struct Frame {
    FrameKind kind;
    std::string_view payload;
};

class FrameSink {
public:
    virtual ~FrameSink() = default;
    // The view is valid only during this call.
    virtual bool onFrame(Frame frame) = 0;
};

// Instances own their receive buffers. Keep one per TCP connection and reset
// it before feeding bytes from a new connection.
class FrameParser {
public:
    void reset();
    bool feed(std::string_view bytes, FrameSink& sink);

private:
    static constexpr std::size_t headerSize = 15;
    static constexpr std::size_t trailerSize = 7;
    static constexpr std::size_t maxFrameSize = 8192;
    static constexpr std::size_t maxPreambleSize = 512;

    std::array<char, maxFrameSize> buffer_{};
    std::size_t used_ = 0;
    std::size_t expected_ = 0;
    unsigned preambleBreaks_ = 0;
    bool beginning_ = true;
    bool inPreamble_ = false;
    bool failed_ = false;
    FrameKind kind_ = FrameKind::Data;
};

struct AudioChunk {
    std::uint32_t counter;
    std::string_view mp3;
};

bool parseAudio(std::string_view payload, AudioChunk& chunk);

struct ScannerUpdate {
    std::string_view display;
    std::string_view activity;
    std::string_view xml;
};

bool isSds200MonitorReply(std::string_view payload);
bool parseScannerUpdate(std::string_view payload, ScannerUpdate& update);
std::string_view scannerAttribute(std::string_view xml, std::string_view element,
                                  std::string_view attribute);

}  // namespace proscan
