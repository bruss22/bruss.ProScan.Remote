#if defined(PROSCAN_CLASSIC_CYD)
#include "bluetooth_audio.h"

#include <BluetoothA2DPSource.h>
#include <esp32-hal-alloc-bt-classic-mem.h>
#include <array>
#include <atomic>

namespace proscan::bluetoothAudio {
namespace {

BluetoothA2DPSource source;
std::atomic<bool> linkUp{false};
portMUX_TYPE pcmLock = portMUX_INITIALIZER_UNLOCKED;
std::array<std::int16_t, 1728> queue{};
std::size_t head = 0;
std::size_t used = 0;
std::int16_t current = 0;
bool repeat = false;

int32_t getFrames(Frame* frames, int32_t count) {
    portENTER_CRITICAL(&pcmLock);
    for (int32_t i = 0; i < count; ++i) {
        // RSOIP is 22.05 kHz mono. A2DP consumes 44.1 kHz stereo.
        if (!repeat) {
            current = 0;
            if (used) {
                current = queue[head];
                head = (head + 1) % queue.size();
                --used;
            }
        }
        frames[i] = Frame(current);
        repeat = !repeat;
    }
    portEXIT_CRITICAL(&pcmLock);
    return count;
}

void connectionChanged(esp_a2d_connection_state_t state, void*) {
    clear();
    linkUp.store(state == ESP_A2D_CONNECTION_STATE_CONNECTED);
}

}  // namespace

void begin(const char* receiver, bool findNew) {
    if (findNew) source.clean_last_connection();
    source.set_default_bt_mode(ESP_BT_MODE_CLASSIC_BT);
    source.set_local_name("ProScan Remote");
    source.set_ssp_enabled(true);
    source.set_auto_reconnect(true);
    source.set_data_callback_in_frames(getFrames);
    source.set_on_connection_state_changed(connectionChanged);
    if (receiver[0]) {
        source.start(receiver);
    } else {
        source.start(std::vector<const char*>{"Chevrolet MyLink", "Chevrolet", "MyLink", "myChevrolet", "Silverado"});
    }
}

bool connected() {
    return linkUp.load();
}

void clear() {
    portENTER_CRITICAL(&pcmLock);
    head = 0;
    used = 0;
    current = 0;
    repeat = false;
    portEXIT_CRITICAL(&pcmLock);
}

std::size_t append(const std::int16_t* samples, std::size_t count) {
    if (count > queue.size()) {
        samples += count - queue.size();
        count = queue.size();
    }
    portENTER_CRITICAL(&pcmLock);
    // Keep the newest audio if the receiver consumes it too slowly.
    if (count > queue.size() - used) {
        const std::size_t drop = count - (queue.size() - used);
        head = (head + drop) % queue.size();
        used -= drop;
    }
    for (std::size_t i = 0; i < count; ++i)
        queue[(head + used + i) % queue.size()] = samples[i];
    used += count;
    portEXIT_CRITICAL(&pcmLock);
    return count;
}

}  // namespace proscan::bluetoothAudio
#endif
