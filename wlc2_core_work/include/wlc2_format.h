#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wlc2fmt {
// WLC2 Core v0.1: explicit little-endian wire format. Independent of FFmpeg.
// Performance skapas inte längre, men värdet finns kvar så att äldre filer går att öppna.
enum class Profile : uint8_t { Lossless=0, Performance=1 };
enum class Kind : uint8_t { Video=1, Audio=2 };
enum class Pixel : uint16_t { YUV420P8=1, YUV422P10=2, YUV444P10=3, YUV444P12=4, GBRP12=5, GBRAP12=6, YUVA444P12=7,
 // Tillagda för förlustfri konvertering från fler källor (ProRes 4:2:2 12-bit, WLC1/HAP RGB m.m.)
 YUV422P12=8, YUVA444P10=9, YUV420P10=10, YUV422P8=11, YUV444P8=12, RGB8=13, RGBA8=14, GBRP10=15 };
constexpr uint16_t PIXEL_MAX=15;
enum class Sample : uint16_t { PCM_S16LE=1, PCM_S24LE=2, PCM_S32LE=3, PCM_F32LE=4 };
constexpr uint16_t SAMPLE_MAX=4;
constexpr uint64_t PACKET_COUNT_MAX=50000000; // flera timmar med många ljudspår
struct Color {
 uint16_t primaries=2, transfer=2, matrix=2, range=0, chroma_location=0;
 // HDR static metadata is reserved for a future version; do not infer it.
};
struct Plane { uint32_t width=0,height=0,row_bytes=0; };
struct HDRMetadata {
 bool mastering_present=false, light_present=false;
 // SMPTE ST 2086 mastering display primaries/white point in 0.00002 units;
 // luminance in 0.0001 cd/m2. Values are signaled, not converted.
 uint16_t primaries_x[3]{}, primaries_y[3]{};
 uint16_t white_x=0,white_y=0;
 uint32_t max_luminance=0,min_luminance=0;
 uint16_t max_cll=0,max_fall=0;
};
struct Stream {
 uint32_t id=0; Kind kind=Kind::Video; Profile profile=Profile::Lossless;
 uint32_t time_num=1,time_den=30;
 uint32_t width=0,height=0; Pixel pixel=Pixel::YUV444P12; Color color;
 std::vector<Plane> planes; HDRMetadata hdr;
 uint32_t sample_rate=0; Sample sample=Sample::PCM_S24LE;
 uint16_t channels=0; uint64_t channel_mask=0;
};
struct Packet {
 uint32_t stream_id=0; int64_t pts=0; int64_t duration=0;
 std::vector<uint8_t> bytes; // original decoded payload
 bool use_lz4=false; // Requires WLC2_ENABLE_LZ4 build flag
 bool predict=false; // Bild: prova även förlustfri prediktion och spara den minsta (StreamWriter)
};
struct File { std::vector<Stream> streams; std::vector<Packet> packets; };
bool write(const std::string& path,const File& file,std::string& error);
bool read(const std::string& path,File& file,std::string& error);
}
