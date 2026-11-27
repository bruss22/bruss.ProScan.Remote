#include "rsoip.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "vendor/minimp3/minimp3.h"

using namespace proscan;

static void require(bool success, const char* message) {
    if (success) return;
    std::cerr << message << '\n';
    std::exit(1);
}

class CaptureSink : public FrameSink {
public:
    bool onFrame(Frame frame) override {
        if (!connected) {
            connected = frame.kind == FrameKind::Data && isSds200MonitorReply(frame.payload);
            return connected;
        }
        if (frame.kind == FrameKind::Audio) {
            AudioChunk chunk{};
            if (!parseAudio(frame.payload, chunk)) return false;
            if (audioCount && counter + 1 != chunk.counter) return false;
            counter = chunk.counter;
            ++audioCount;
            audio.append(chunk.mp3);
            return true;
        }
        ScannerUpdate update{};
        if (!parseScannerUpdate(frame.payload, update)) return false;
        if (scannerAttribute(update.xml, "ScannerInfo", "Mode").empty() ||
            scannerAttribute(update.xml, "Property", "Sig").empty() ||
            scannerAttribute(update.xml, "SiteFrequency", "Freq").empty()) return false;
        if (!scannerAttribute(update.xml, "TGID", "Name").empty()) ++namedChannels;
        ++displayCount;
        return true;
    }

    bool connected = false;
    std::uint32_t counter = 0;
    std::size_t audioCount = 0;
    std::string audio;
    std::size_t displayCount = 0;
    std::size_t namedChannels = 0;
};

static void requireDecodedAudio(const std::string& audio) {
    mp3dec_t decoder{};
    mp3dec_init(&decoder);
    mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    std::size_t decoded = 0;
    for (std::size_t offset = 0; offset + 4 <= audio.size();) {
        mp3dec_frame_info_t info{};
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(audio.data() + offset);
        const int samples = mp3dec_decode_frame(&decoder, bytes, audio.size() - offset, pcm, &info);
        if (info.frame_bytes <= 0) break;
        offset += info.frame_bytes;
        if (!samples) continue;
        require(info.channels == 1 && info.hz == 22050 && info.bitrate_kbps == 16,
                "Unexpected decoded audio format");
        decoded += samples;
    }
    require(decoded > 22050, "Capture must yield at least one second of PCM");
}

int main(int argc, char** argv) {
    require(argc == 4, "Usage: replay SERVER_TCP_STREAM EXPECTED_PS30 EXPECTED_AUDIO");
    std::ifstream file(argv[1], std::ios::binary);
    require(file.is_open(), "Cannot open TCP stream");
    const std::string stream{std::istreambuf_iterator<char>(file), {}};
    FrameParser parser;

    for (const std::size_t stride : {1, 3, 15, 512, 1460}) {
        CaptureSink sink;
        parser.reset();
        const std::string_view bytes(stream);
        for (std::size_t offset = 0; offset < bytes.size(); offset += stride) {
            require(parser.feed(bytes.substr(offset, stride), sink), "Capture rejected");
        }
        require(sink.connected, "Missing PS01 reply");
        require(sink.displayCount == std::stoul(argv[2]), "Unexpected display frame count");
        require(sink.namedChannels > 0, "No named talkgroups in capture");
        require(sink.audioCount == std::stoul(argv[3]) && !sink.audio.empty(),
                "Unexpected audio frame count");
        if (stride == 1460) requireDecodedAudio(sink.audio);
    }

    CaptureSink sink;
    parser.reset();
    require(!parser.feed("STARTDAT 00000 ", sink), "Accepted undersized frame");
    require(!parser.feed(stream, sink), "Continued after a framing error");
    parser.reset();
    require(!parser.feed("STARTDAT 99999 ", sink), "Accepted oversized frame");
    parser.reset();
    require(!parser.feed("STARTDAT 00022  ENDAUD", sink), "Accepted incorrect trailer");
    std::cout << "Capture replay passed at five TCP chunk sizes\n";
}
