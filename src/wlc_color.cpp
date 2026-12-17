#include "wlc.h"
#include <algorithm>

namespace wlc {

static inline uint8_t clamp_u8(int v) {
    return static_cast<uint8_t>(std::max(0, std::min(255, v)));
}

// CPU-referens för avkodning (på GPU görs detta i en 4-raders shader)
void ycocg_r_to_rgba(const uint8_t* src_ycocg, uint8_t* dst_rgba, uint32_t width, uint32_t height) {
    const size_t pixel_count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < pixel_count; ++i) {
        const int y  = src_ycocg[i * 4 + 0];
        const int co = (static_cast<int>(src_ycocg[i * 4 + 1]) - 128) * 2;
        const int cg = (static_cast<int>(src_ycocg[i * 4 + 2]) - 128) * 2;
        const uint8_t a = src_ycocg[i * 4 + 3];

        const int tmp = y - (cg >> 1);
        const int g   = cg + tmp;
        const int b   = tmp - (co >> 1);
        const int r   = b + co;

        dst_rgba[i * 4 + 0] = clamp_u8(r);
        dst_rgba[i * 4 + 1] = clamp_u8(g);
        dst_rgba[i * 4 + 2] = clamp_u8(b);
        dst_rgba[i * 4 + 3] = a;
    }
}

} // namespace wlc
