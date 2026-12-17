#pragma once
#include "wlc2_format.h"
#include <cstddef>
#include <cstdint>
#include <vector>
// Förlustfri prediktion för WLC2-bilder (paketkodning 2).
// Bilden delas i oberoende skivor. Varje rad förutsägs från vänster och/eller övre granne,
// och skillnaderna lagras med så få bitar som möjligt. Alla räkneoperationer är modulo 2^16
// (2^8 för 8-bitarsformat), så varje möjlig byteföljd återskapas exakt.
namespace wlc2fmt {
bool predict_encode(const Stream& video, const std::vector<uint8_t>& raw, std::vector<uint8_t>& out);
bool predict_decode(const Stream& video, const uint8_t* data, size_t size, std::vector<uint8_t>& raw, size_t raw_size);
}
