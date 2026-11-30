#pragma once

#include <array>
#if defined(PROSCAN_CLASSIC_CYD)
#include <driver/dac_continuous.h>
#else
#include <driver/i2s_pdm.h>
#endif

#include "bluetooth_audio.h"
#include "rsoip.h"
#include "vendor/minimp3/minimp3.h"

namespace proscan {

class Speaker {
public:
    bool begin();
    void reset();
    void append(AudioChunk chunk);
    void poll(unsigned volume, bool muted);
    bool ready() const {
#if defined(PROSCAN_CLASSIC_CYD)
        if (bluetoothAudio::connected()) return true;
#endif
        return channel_ != nullptr;
    }
    std::uint32_t samplesSubmitted() const { return samplesSubmitted_; }

private:
#if defined(PROSCAN_CLASSIC_CYD)
    dac_continuous_handle_t channel_ = nullptr;
    std::array<std::uint8_t, MINIMP3_MAX_SAMPLES_PER_FRAME> dacSamples_{};
#else
    i2s_chan_handle_t channel_ = nullptr;
#endif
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
