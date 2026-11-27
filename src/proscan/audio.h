#pragma once

#include <array>
#include <driver/i2s_pdm.h>

#include "rsoip.h"
#include "vendor/minimp3/minimp3.h"

namespace proscan {

class Speaker {
public:
    bool begin();
    void reset();
    void append(AudioChunk chunk);
    void poll(unsigned volume, bool muted);
    bool ready() const { return channel_ != nullptr; }
    std::uint32_t samplesSubmitted() const { return samplesSubmitted_; }

private:
    i2s_chan_handle_t channel_ = nullptr;
    mp3dec_t decoder_{};
    std::array<std::uint8_t, 2048> compressed_{};
    std::array<mp3d_sample_t, MINIMP3_MAX_SAMPLES_PER_FRAME> pcm_{};
    std::size_t used_ = 0;
    std::size_t sent_ = 0;
    std::size_t bytesReady_ = 0;
    std::uint32_t counter_ = 0;
    std::uint32_t samplesSubmitted_ = 0;
    bool haveCounter_ = false;
    bool primed_ = false;
};

}  // namespace proscan
