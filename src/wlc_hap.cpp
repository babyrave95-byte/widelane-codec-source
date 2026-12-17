#include "wlc_hap.h"
#include "rgbcx.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

namespace wlchap {
namespace {

// --- Snappy (råformatet), tillräckligt för HAP-sektioner ---
void put_literal(std::vector<uint8_t>& out, const uint8_t* p, size_t len) {
    while (len > 0) {
        const size_t n = std::min<size_t>(len, 65536);
        const uint32_t l = static_cast<uint32_t>(n - 1);
        if (l < 60) {
            out.push_back(static_cast<uint8_t>(l << 2));
        } else if (l < 256) {
            out.push_back(60 << 2);
            out.push_back(static_cast<uint8_t>(l));
        } else {
            out.push_back(61 << 2);
            out.push_back(static_cast<uint8_t>(l));
            out.push_back(static_cast<uint8_t>(l >> 8));
        }
        out.insert(out.end(), p, p + n);
        p += n;
        len -= n;
    }
}

void put_copy(std::vector<uint8_t>& out, size_t offset, size_t len) { // offset < 65536
    while (len > 0) {
        size_t n = std::min<size_t>(len, 64);
        out.push_back(static_cast<uint8_t>(((n - 1) << 2) | 2));
        out.push_back(static_cast<uint8_t>(offset));
        out.push_back(static_cast<uint8_t>(offset >> 8));
        len -= n;
    }
}

uint32_t load32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

void snappy_compress(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    uint32_t n = static_cast<uint32_t>(in.size());
    while (n >= 128) { out.push_back(static_cast<uint8_t>(n | 128)); n >>= 7; }
    out.push_back(static_cast<uint8_t>(n));

    constexpr int BITS = 15;
    std::vector<uint32_t> table(1u << BITS, 0); // position + 1, 0 = tom
    const uint8_t* base = in.data();
    const size_t size = in.size();
    size_t pos = 0, lit = 0;
    while (pos + 4 <= size) {
        const uint32_t v = load32(base + pos);
        uint32_t& slot = table[(v * 0x1e35a7bdu) >> (32 - BITS)];
        const size_t cand = slot;
        slot = static_cast<uint32_t>(pos + 1);
        if (cand && pos - (cand - 1) < 65536 && load32(base + cand - 1) == v) {
            const size_t m = cand - 1;
            size_t len = 4;
            while (pos + len < size && base[m + len] == base[pos + len]) ++len;
            put_literal(out, base + lit, pos - lit);
            put_copy(out, pos - m, len);
            pos += len;
            lit = pos;
        } else {
            pos += 1 + ((pos - lit) >> 6); // hoppa snabbare genom inkompressibel data
        }
    }
    put_literal(out, base + lit, size - lit);
}

} // namespace

bool encode_frame(const uint8_t* rgba, size_t stride, uint32_t width, uint32_t height,
                  bool alpha, std::vector<uint8_t>& packet) {
    static std::once_flag once;
    std::call_once(once, [] { rgbcx::init(); });
    if (!rgba || !width || !height || width > 16384 || height > 16384) return false;

    const uint32_t bx_count = (width + 3) / 4, by_count = (height + 3) / 4;
    const size_t block_size = alpha ? 16 : 8;
    std::vector<uint8_t> dxt(static_cast<size_t>(bx_count) * by_count * block_size);

    auto worker = [&](uint32_t by0, uint32_t by1) {
        uint8_t px[64];
        for (uint32_t by = by0; by < by1; ++by) {
            for (uint32_t bx = 0; bx < bx_count; ++bx) {
                for (uint32_t y = 0; y < 4; ++y) {
                    const uint8_t* row = rgba + static_cast<size_t>(std::min(by * 4 + y, height - 1)) * stride;
                    for (uint32_t x = 0; x < 4; ++x)
                        std::memcpy(px + (y * 4 + x) * 4, row + std::min(bx * 4 + x, width - 1) * 4, 4);
                }
                uint8_t* dst = &dxt[(static_cast<size_t>(by) * bx_count + bx) * block_size];
                // 3-färgsblock avstängda: de kan tolkas som genomskinligt svart av spelare.
                if (alpha) rgbcx::encode_bc3(10, dst, px);
                else rgbcx::encode_bc1(10, dst, px, false, false);
            }
        }
    };
    const unsigned threads = std::min(std::max(1u, std::thread::hardware_concurrency()), by_count);
    const uint32_t rows = (by_count + threads - 1) / threads;
    std::vector<std::thread> pool;
    for (uint32_t y = rows; y < by_count; y += rows) pool.emplace_back(worker, y, std::min(by_count, y + rows));
    worker(0, std::min(by_count, rows));
    for (auto& t : pool) t.join();

    std::vector<uint8_t> packed;
    packed.reserve(dxt.size());
    snappy_compress(dxt, packed);
    const bool use_snappy = packed.size() < dxt.size();
    const std::vector<uint8_t>& payload = use_snappy ? packed : dxt;

    packet.clear();
    packet.reserve(payload.size() + 8);
    const uint32_t n = static_cast<uint32_t>(payload.size());
    const uint8_t type = static_cast<uint8_t>((use_snappy ? 0xB0 : 0xA0) | (alpha ? 0x0E : 0x0B));
    const bool small = n < (1u << 24);
    for (int i = 0; i < 3; ++i) packet.push_back(small ? static_cast<uint8_t>(n >> (8 * i)) : 0);
    packet.push_back(type);
    if (!small) for (int i = 0; i < 4; ++i) packet.push_back(static_cast<uint8_t>(n >> (8 * i)));
    packet.insert(packet.end(), payload.begin(), payload.end());
    return true;
}
} // namespace wlchap
