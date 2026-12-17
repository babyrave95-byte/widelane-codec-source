#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
// Egen HAP-kodare (Hap1 = DXT1, Hap5 = DXT5, Snappy-packad), eftersom Homebrews FFmpeg
// saknar HAP-kodning. Filerna följer Vidvox HAP-specifikation.
namespace wlchap {
constexpr uint32_t TAG_HAP       = 0x31706148; // 'Hap1'
constexpr uint32_t TAG_HAP_ALPHA = 0x35706148; // 'Hap5'
bool encode_frame(const uint8_t* rgba, size_t stride, uint32_t width, uint32_t height,
                  bool alpha, std::vector<uint8_t>& packet);
}
