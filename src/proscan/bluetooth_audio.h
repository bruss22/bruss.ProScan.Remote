#pragma once

#if defined(PROSCAN_CLASSIC_CYD)
#include <cstddef>
#include <cstdint>

namespace proscan::bluetoothAudio {

void begin(const char* receiver, bool findNew);
bool connected();
void clear();
std::size_t append(const std::int16_t* samples, std::size_t count);

}  // namespace proscan::bluetoothAudio
#endif
