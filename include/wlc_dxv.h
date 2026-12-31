#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>
// Egen DXV3-kodare för Resolume. FFmpegs egen klarar bara normal kvalitet utan alfa.
// Skriven efter FFmpegs öppna avkodare (libavcodec/dxv.c, LGPL 2.1+). Inget är hämtat från Resolumes program.
namespace wlcdxv {
enum class Texture {
    DXT1, // normal kvalitet
    DXT5, // normal kvalitet, premultiplicerad alfa
    YCG6, // hög kvalitet: Y i full upplösning, CoCg i halv
    YG10  // hög kvalitet med alfa
};
constexpr uint32_t TAG = 0x33445844; // 'DXD3'
// rgba: 8 bitar, rak (inte premultiplicerad) alfa.
bool encode_frame(const uint8_t* rgba, size_t stride, uint32_t width, uint32_t height,
                  Texture texture, std::vector<uint8_t>& packet);
}
