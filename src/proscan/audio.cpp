#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "audio.h"
#include "bluetooth_audio.h"

#include <algorithm>
#include <cstring>

namespace proscan {
namespace {

constexpr unsigned sampleRate = 22050;
#if !defined(PROSCAN_CLASSIC_CYD)
constexpr gpio_num_t speakerOutput = GPIO_NUM_26;
#endif
constexpr std::size_t prebuffer = 206;

bool isStreamHeader(const std::uint8_t* bytes) {
    // MPEG-2 Layer III, 16 kbps, 22.05 kHz, mono. Ignore the optional
    // protection, padding and private bits when looking for frame sync.
    return bytes[0] == 0xff && (bytes[1] & 0xfe) == 0xf2 &&
           (bytes[2] & 0xfc) == 0x20 && (bytes[3] & 0xc0) == 0xc0;
}

}  // namespace

bool Speaker::begin() {
#if defined(PROSCAN_CLASSIC_CYD)
    dac_continuous_config_t config{};
    config.chan_mask = DAC_CHANNEL_MASK_CH1; // GPIO26, the CYD speaker amplifier input
    config.desc_num = 4;
    config.buf_size = 512;
    config.freq_hz = sampleRate;
    if (dac_continuous_new_channels(&config, &channel_) != ESP_OK) return false;
    if (dac_continuous_enable(channel_) != ESP_OK) {
        dac_continuous_del_channels(channel_);
        channel_ = nullptr;
        return false;
    }
#else
    i2s_chan_config_t channelConfig = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channelConfig.dma_desc_num = 4;
    channelConfig.dma_frame_num = 256;
    channelConfig.auto_clear = true;
    if (i2s_new_channel(&channelConfig, &channel_, nullptr) != ESP_OK) return false;

    i2s_pdm_tx_config_t pdm{};
    pdm.clk_cfg = I2S_PDM_TX_CLK_DEFAULT_CONFIG(sampleRate);
    pdm.slot_cfg = I2S_PDM_TX_SLOT_DAC_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO);
    pdm.gpio_cfg.clk = GPIO_NUM_NC;
    pdm.gpio_cfg.dout = speakerOutput;
#if SOC_I2S_PDM_MAX_TX_LINES > 1
    pdm.gpio_cfg.dout2 = GPIO_NUM_NC;
#endif
    if (i2s_channel_init_pdm_tx_mode(channel_, &pdm) != ESP_OK ||
        i2s_channel_enable(channel_) != ESP_OK) {
        i2s_del_channel(channel_);
        channel_ = nullptr;
        return false;
    }
#endif
    reset();
    return true;
}

void Speaker::reset() {
#if defined(PROSCAN_CLASSIC_CYD)
    bluetoothAudio::clear();
#endif
    used_ = 0;
    sent_ = 0;
    bytesReady_ = 0;
    haveCounter_ = false;
    primed_ = false;
    decoder_ = {};
    mp3dec_init(&decoder_);
}

void Speaker::append(AudioChunk chunk) {
    if (!ready()) return;
    if ((haveCounter_ && chunk.counter != counter_ + 1) ||
        chunk.mp3.size() > compressed_.size() - used_) reset();
    if (chunk.mp3.size() > compressed_.size()) return;
    counter_ = chunk.counter;
    haveCounter_ = true;
    std::memcpy(compressed_.data() + used_, chunk.mp3.data(), chunk.mp3.size());
    used_ += chunk.mp3.size();
}

void Speaker::poll(unsigned volume, bool muted) {
    if (!ready()) return;
#if defined(PROSCAN_CLASSIC_CYD)
    const bool viaBluetooth = bluetoothAudio::connected();
    if (muted) bluetoothAudio::clear();
    if (viaBluetooth || !channel_) sent_ = bytesReady_;
#endif
    if (sent_ < bytesReady_) {
#if defined(PROSCAN_CLASSIC_CYD)
        auto* pcm = dacSamples_.data();
        if (muted) std::memset(pcm + sent_, 128, bytesReady_ - sent_);
        std::size_t written = 0;
        dac_continuous_write(channel_, pcm + sent_, bytesReady_ - sent_, &written, 0);
        samplesSubmitted_ += written;
#else
        auto* pcm = reinterpret_cast<std::uint8_t*>(pcm_.data());
        if (muted) std::memset(pcm + sent_, 0, bytesReady_ - sent_);
        std::size_t written = 0;
        i2s_channel_write(channel_, pcm + sent_, bytesReady_ - sent_, &written, 0);
        samplesSubmitted_ += written / sizeof(pcm_[0]);
#endif
        sent_ += written;
        if (sent_ < bytesReady_) return;
    }
    if (!primed_ && used_ < prebuffer) return;
    primed_ = true;

    std::size_t offset = 0;
    while (offset + 4 <= used_ && !isStreamHeader(compressed_.data() + offset)) ++offset;
    if (offset) {
        used_ -= offset;
        std::memmove(compressed_.data(), compressed_.data() + offset, used_);
    }
    if (used_ < 4) return;
    const std::size_t frameSize = 52 + ((compressed_[2] >> 1) & 1);
    if (used_ < frameSize) return;

    mp3dec_frame_info_t info{};
    const int samples = mp3dec_decode_frame(&decoder_, compressed_.data(), frameSize, pcm_.data(), &info);
    used_ -= frameSize;
    std::memmove(compressed_.data(), compressed_.data() + frameSize, used_);
    if (samples <= 0 || info.channels != 1 || info.hz != sampleRate) return;

    const int gain = muted ? 0 : std::min(volume, 100u);
    sent_ = 0;
#if defined(PROSCAN_CLASSIC_CYD)
    if (viaBluetooth) {
        for (int i = 0; i < samples; ++i) pcm_[i] = static_cast<int>(pcm_[i]) * gain / 100;
        if (!muted) samplesSubmitted_ += bluetoothAudio::append(pcm_.data(), samples);
        bytesReady_ = 0;
        return;
    }
    for (int i = 0; i < samples; ++i) {
        const int sample = static_cast<int>(pcm_[i]) * gain / 100;
        dacSamples_[i] = (sample + 32768) / 256;
    }
    bytesReady_ = samples;
#else
    for (int i = 0; i < samples; ++i) pcm_[i] = static_cast<int>(pcm_[i]) * gain / 100;
    bytesReady_ = samples * sizeof(pcm_[0]);
#endif
}

}  // namespace proscan
