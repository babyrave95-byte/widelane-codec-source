#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Läsning och skrivning av NotchLC (.mov med taggen "nclc"). Egen kodare och avkodare utan kod från Notch. Egen avkodare, eftersom FFmpeg till och med 9.1 ger fel alfa och små färgfel.
//
// Bilden är 12 bitar YCbCr 4:4:4, fullt omfång och alltid BT.601-matris (uppmätt mot ProRes-original i SD och HD), plus valfri alfa:
//   Y:     block om 4x4 med 12-bitars ändvärden och 1-4 bitar per pixel, olika för varje rad
//   CbCr:  rutor om 16x16 med 8-bitars ändvärden, delade i 16x16-, 8x8- eller 4x4-block
//   alfa:  rutor om 16x16, varje 4x4-block är genomskinligt, täckande eller interpolerat i 8 steg
namespace notchlc {

struct Picture {
    uint32_t width = 0, height = 0;
    bool has_alpha = false;
    uint32_t luma_rows = 0, luma_blocks = 0, luma_data = 0; // plats i bufferten, i byte
    uint32_t chroma_tiles = 0, chroma_data = 0;
    uint32_t alpha_tiles = 0, alpha_data = 0;
    uint32_t end = 0;
};

// Packar upp ett paket och kontrollerar huvudet.
bool unpack(const uint8_t* packet, size_t size, Picture& picture, std::vector<uint8_t>& buffer);
// Avkodar till planen Y, Cb, Cr och alfa (12 bitar i uint16). data[3] används bara om bilden har alfa.
bool decode(const Picture& picture, const std::vector<uint8_t>& buffer, uint8_t* const data[4], const ptrdiff_t stride[4]);

// Kodar en bild till ett paket. Samma plan som ovan. data[3] = nullptr ger täckande alfa. Ligger i notchlc_encode.cpp.
bool encode(uint32_t width, uint32_t height, const uint8_t* const data[4], const ptrdiff_t stride[4], std::vector<uint8_t>& packet);
}
