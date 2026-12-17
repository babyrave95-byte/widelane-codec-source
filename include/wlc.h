#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>
// Första versionen av WLC1 (8 bitar, BC7). Skapas inte längre, men gamla filer ska gå att läsa.
// Den nya codecen finns i wlc1.h. Båda använder .mov-taggen WLC1.
namespace wlc {
constexpr uint32_t FOURCC_WLC1 = 0x31434C57;
enum FrameFlags : uint32_t { FLAG_NONE=0, FLAG_HAS_ALPHA=1<<0, FLAG_YCOCG_R=1<<1 };
#pragma pack(push,1)
struct FrameHeader {
 uint32_t magic;
 uint32_t width;
 uint32_t height;
 uint32_t flags;
 uint32_t uncompressed_size;
 uint32_t compressed_size;
};
#pragma pack(pop)
static_assert(sizeof(FrameHeader)==24,"WLC1 header must be 24 bytes");
void ycocg_r_to_rgba(const uint8_t* src_ycocg,uint8_t* dst_rgba,uint32_t width,uint32_t height);
bool decode_frame_to_bc7(const uint8_t* packet_data,size_t packet_size,FrameHeader& out_header,std::vector<uint8_t>& out_bc7_data);
// Hela vägen LZ4 -> BC7 -> YCoCg -> RGBA (tätt packad, width*height*4). Flertrådad.
bool decode_frame_to_rgba(const uint8_t* packet_data,size_t packet_size,FrameHeader& out_header,std::vector<uint8_t>& out_rgba);
}
