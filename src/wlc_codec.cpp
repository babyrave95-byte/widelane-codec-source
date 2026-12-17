#include "wlc.h"
#include "bc7decomp.h"
#include "lz4.h"

#include <cstring>
#include <thread>
#include <vector>
#include <algorithm>

namespace wlc {

bool decode_frame_to_bc7(
    const uint8_t* packet_data,
    size_t packet_size,
    FrameHeader& out_header,
    std::vector<uint8_t>& out_bc7_data
) {
    if (!packet_data || packet_size < sizeof(FrameHeader)) return false;

    std::memcpy(&out_header, packet_data, sizeof(FrameHeader));
    if (out_header.magic != FOURCC_WLC1) return false;
    if (packet_size < sizeof(FrameHeader) + out_header.compressed_size) return false;

    out_bc7_data.resize(out_header.uncompressed_size);

    const int decompressed_bytes = LZ4_decompress_safe(
        reinterpret_cast<const char*>(packet_data + sizeof(FrameHeader)),
        reinterpret_cast<char*>(out_bc7_data.data()),
        static_cast<int>(out_header.compressed_size),
        static_cast<int>(out_header.uncompressed_size)
    );

    return decompressed_bytes == static_cast<int>(out_header.uncompressed_size);
}

bool decode_frame_to_rgba(
    const uint8_t* packet_data,
    size_t packet_size,
    FrameHeader& out_header,
    std::vector<uint8_t>& out_rgba
) {
    thread_local std::vector<uint8_t> bc7_tls;
    std::vector<uint8_t>& bc7 = bc7_tls; // trådarna nedan ska läsa anroparens buffert
    if (!packet_data || packet_size < sizeof(FrameHeader)) return false;
    std::memcpy(&out_header, packet_data, sizeof(FrameHeader));
    const uint32_t w = out_header.width, h = out_header.height;
    if (w == 0 || h == 0 || w > 16384 || h > 16384) return false;
    const uint32_t blocks_x = (w + 3) / 4, blocks_y = (h + 3) / 4;
    if (out_header.uncompressed_size != static_cast<uint64_t>(blocks_x) * blocks_y * 16) return false;
    if (!decode_frame_to_bc7(packet_data, packet_size, out_header, bc7)) return false;

    out_rgba.resize(static_cast<size_t>(w) * h * 4);
    const bool ycocg = (out_header.flags & FLAG_YCOCG_R) != 0;

    auto worker = [&](uint32_t by0, uint32_t by1) {
        uint8_t block[64], rgba[64];
        for (uint32_t by = by0; by < by1; ++by) {
            for (uint32_t bx = 0; bx < blocks_x; ++bx) {
                bc7decomp::unpack_bc7(&bc7[(static_cast<size_t>(by) * blocks_x + bx) * 16],
                                      reinterpret_cast<bc7decomp::color_rgba*>(block));
                const uint8_t* px = block;
                if (ycocg) { ycocg_r_to_rgba(block, rgba, 4, 4); px = rgba; }
                const uint32_t cols = std::min(4u, w - bx * 4), rows = std::min(4u, h - by * 4);
                for (uint32_t y = 0; y < rows; ++y) {
                    std::memcpy(&out_rgba[(static_cast<size_t>(by * 4 + y) * w + bx * 4) * 4], px + y * 16, cols * 4);
                }
            }
        }
    };
    const unsigned threads = std::min(std::max(1u, std::thread::hardware_concurrency()), blocks_y);
    const uint32_t rows = (blocks_y + threads - 1) / threads;
    std::vector<std::thread> pool;
    for (uint32_t y = rows; y < blocks_y; y += rows) pool.emplace_back(worker, y, std::min(blocks_y, y + rows));
    worker(0, std::min(blocks_y, rows));
    for (auto& t : pool) t.join();
    return true;
}

} // namespace wlc
