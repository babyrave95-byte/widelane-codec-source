#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// WLC1 version 2: uppspelningscodec som packas upp på grafikkortet. 8, 10 eller 12 bitar.
//
// Varje bildplan (Y, Cb, Cr eller G, B, R, plus alfa) delas i block om 8x8 pixlar. Ett block lagras som
//   värde = klipp(bas + lutning(x, y) + steg * index)
// där index har 0-8 bitar per pixel. Stegkod 31 betyder i stället att lutningsfälten är blockets omfång:
//   värde = bas + omfång * index / högsta index
// så att båda ändvärdena blir exakta, t.ex. i text och skarpa kanter. Varje pixel kan därför räknas fram för sig, direkt i en shader.
//
// Grafikbufferten består av 32-bitarsord (little endian):
//   1. Gruppord, 4 per grupp om 3 block i sidled: tre blockhuvuden och ordpositionen för gruppens index.
//      Planen ligger efter varandra, rad för rad.
//   2. Index: 2 * bitar ord per block, pixlarna radvis från lägsta biten.
//   Blockhuvud: bas 12 bitar | stegkod 5 | bitkod 3 | lutning x 6 | lutning y 6 (med tecken)
//
// I filen delas bufferten i bitar om 256 kB som packas var för sig med LZ4 när det lönar sig.
namespace wlc1 {

constexpr uint32_t MAGIC = 0x32763157; // "W1v2"
enum Flags : uint32_t { HAS_ALPHA = 1, IS_RGB = 2 };

#pragma pack(push, 1)
struct Header {
    uint32_t magic = MAGIC;
    uint8_t version = 1;
    uint8_t depth = 10;              // 8, 10 eller 12
    uint8_t planes = 3;              // 3 eller 4
    uint8_t chroma_shift = 0;        // x i låga fyra bitarna, y i höga
    uint32_t flags = 0;
    uint32_t width = 0, height = 0;
    uint8_t primaries = 2, transfer = 2, matrix = 2, range = 0, chroma_location = 0;
    uint8_t reserved[7] = {};
    uint32_t raw_size = 0;           // grafikbuffertens storlek i byte
    uint32_t chunks = 0;
    uint64_t checksum = 0;           // XXH64 av grafikbufferten
};
#pragma pack(pop)
static_assert(sizeof(Header) == 48, "WLC1 header must be 48 bytes");

struct Plane { uint32_t width, height, blocks_x, blocks_y, groups_x, first_group; };
// Planens mått och plats i bufferten. Returnerar antal grupper totalt, 0 = ogiltigt huvud.
uint32_t layout(const Header& h, Plane out[4]);

constexpr int STEPS[32] = {1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 20, 24, 28, 32,
                           40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 256, 384, 512, 1024, 2048, 0};
constexpr int ENDPOINTS = 31; // stegkoden för läget med exakta ändvärden
constexpr int BITS[8] = {0, 1, 2, 3, 4, 5, 6, 8};

// quality 1-4: kompakt, standard, hög, master. Plan: 8 bitar = uint8, annars uint16 i lägsta bitarna.
bool encode(Header h, const uint8_t* const data[4], const ptrdiff_t stride[4], int quality, std::vector<uint8_t>& packet);
bool is_packet(const uint8_t* packet, size_t size);
// Packar upp till grafikbufferten. Det är allt processorn gör vid uppspelning.
bool unpack(const uint8_t* packet, size_t size, Header& h, std::vector<uint8_t>& buffer, bool verify);
// Avkodar bildplanen på processorn (för konvertering). Exakt samma resultat som shadern.
bool decode(const Header& h, const std::vector<uint8_t>& buffer, uint8_t* const data[4], const ptrdiff_t stride[4]);

// Fragmentshader (GLSL 1.50) som avkodar ett plan till en textur med en kanal.
extern const char* const FRAGMENT_SHADER;
}
