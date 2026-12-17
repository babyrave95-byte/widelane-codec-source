#include "wlc1.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>

#include <lz4.h>
#define XXH_NAMESPACE LZ4_
#include <xxhash.h>

namespace wlc1 {
namespace {

constexpr uint32_t CHUNK = 256 * 1024;
constexpr uint32_t STORED = 0x80000000u; // biten är lagrad utan LZ4

template <class Fn> void parallel(uint32_t count, Fn&& fn) {
    const unsigned n = std::min<unsigned>(std::max(1u, std::thread::hardware_concurrency()), count);
    std::atomic<uint32_t> next{0};
    auto work = [&] { for (uint32_t i; (i = next.fetch_add(1)) < count;) fn(i); };
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < n; ++t) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

// Lutningen räknas i hela steg för 12 bitar och fjärdedels steg för 8 och 10 bitar.
inline int slope_scale(int depth) { return depth == 12 ? 4 : 1; }
inline int slope(int gx, int gy, int scale, int x, int y) { return ((gx * (2 * x - 7) + gy * (2 * y - 7)) * scale) >> 3; }
inline int sign6(uint32_t v) { return int(v << 26) >> 26; }

// Tillåtet steg i 12-bitarsnivåer: i jämna ytor, i detaljer, och största andel av blockets omfång.
struct Tuning { float flat, step, share; };
constexpr Tuning QUALITY[4] = {{8, 40, 0.5f}, {4, 16, 0.34f}, {4, 10, 0.25f}, {2, 4, 0.25f}};

struct Choice { int bits_code = 0, step_code = 0, base = 0, range = 0, gx = 0, gy = 0; float error = 0; };

// Väljer bitar och steg för ett block med givna gränser på skillnaderna.
Choice choose(int lo, int hi, const Tuning& q, float unit, bool sloped) {
    Choice c;
    c.range = hi - lo;
    c.base = lo;
    // Jämna ytor får fina steg så att toningar inte blir randiga. Skarpa kanter tål grövre.
    const float step = std::clamp(c.range * q.share, q.flat * unit, q.step * unit) + float(c.range) / 96.0f;
    if (float(c.range) <= q.flat * unit) {
        c.base += c.range / 2;
        return c;
    }
    c.bits_code = 1;
    while (c.bits_code < 7 && float(c.range) > float((1 << BITS[c.bits_code]) - 1) * step) ++c.bits_code;
    const int levels = (1 << BITS[c.bits_code]) - 1;
    if (!sloped && c.range > levels) {
        c.step_code = ENDPOINTS;
        c.error = float(c.range) / levels;
        return c;
    }
    while (c.step_code < 30 && STEPS[c.step_code] * levels < c.range) ++c.step_code;
    c.error = float(STEPS[c.step_code]);
    return c;
}

// Kodar ett block. Returnerar blockhuvudet och lägger index sist i 'out'.
uint32_t encode_block(const int* px, int depth, const Tuning& q, std::vector<uint32_t>& out) {
    const float unit = depth == 12 ? 1.0f : depth == 10 ? 0.25f : 0.0625f;
    const int scale = slope_scale(depth), top = (1 << depth) - 1;
    int lo = px[0], hi = px[0];
    for (int i = 0; i < 64; ++i) { lo = std::min(lo, px[i]); hi = std::max(hi, px[i]); }
    Choice best = choose(lo, hi, q, unit, false);

    int diff[64];
    std::memcpy(diff, px, sizeof diff);
    if (best.bits_code) {
        int sx = 0, sy = 0; // minsta kvadratanpassat plan
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) { sx += (2 * x - 7) * px[y * 8 + x]; sy += (2 * y - 7) * px[y * 8 + x]; }
        const float k = 4.0f / (672.0f * scale);
        const int gx = std::clamp(int(std::lround(sx * k)), -32, 31), gy = std::clamp(int(std::lround(sy * k)), -32, 31);
        if (gx || gy) {
            int flat[64], l = 1 << 20, u = -(1 << 20);
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) flat[y * 8 + x] = px[y * 8 + x] - slope(gx, gy, scale, x, y);
            for (int i = 0; i < 64; ++i) { l = std::min(l, flat[i]); u = std::max(u, flat[i]); }
            if (l >= 0 && u <= 4095) {
                const Choice c = choose(l, u, q, unit, true);
                if (c.bits_code < best.bits_code || (c.bits_code == best.bits_code && c.error < best.error)) {
                    best = c;
                    best.gx = gx;
                    best.gy = gy;
                    std::memcpy(diff, flat, sizeof diff);
                }
            }
        }
    }
    best.base = std::clamp(best.base, 0, best.gx || best.gy ? 4095 : top);

    const int bits = BITS[best.bits_code], levels = (1 << bits) - 1;
    const bool ends = best.step_code == ENDPOINTS;
    // Avrundad division: (skillnad * mul + div / 2) / div
    const int mul = ends ? levels : 1, div = ends ? best.range : STEPS[best.step_code];
    uint64_t acc = 0;
    int filled = 0;
    for (int i = 0; bits && i < 64; ++i) {
        acc |= uint64_t(std::clamp(((diff[i] - best.base) * mul + div / 2) / div, 0, levels)) << filled;
        filled += bits;
        if (filled >= 32) { out.push_back(uint32_t(acc)); acc >>= 32; filled -= 32; }
    }
    const uint32_t tail = ends ? uint32_t(best.range) : uint32_t(best.gx & 63) | uint32_t(best.gy & 63) << 6;
    return uint32_t(best.base) | uint32_t(best.step_code) << 12 | uint32_t(best.bits_code) << 17 | tail << 20;
}

inline int block_bits(uint32_t head) { return BITS[(head >> 17) & 7]; }

template <class T> void load_block(const uint8_t* src, ptrdiff_t stride, const Plane& p, uint32_t bx, uint32_t by, int top, int* px) {
    for (uint32_t y = 0; y < 8; ++y) {
        const T* row = reinterpret_cast<const T*>(src + ptrdiff_t(std::min(by * 8 + y, p.height - 1)) * stride);
        for (uint32_t x = 0; x < 8; ++x) px[y * 8 + x] = std::min<int>(row[std::min(bx * 8 + x, p.width - 1)], top);
    }
}

template <class T> void store_block(uint32_t head, const uint32_t* words, const Plane& p, uint32_t bx, uint32_t by,
                                    int depth, uint8_t* dst, ptrdiff_t stride) {
    const int base = int(head & 4095), step = STEPS[(head >> 12) & 31], bits = block_bits(head);
    const bool ends = ((head >> 12) & 31) == ENDPOINTS;
    const int gx = ends ? 0 : sign6(head >> 20), gy = ends ? 0 : sign6(head >> 26), range = int(head >> 20), scale = slope_scale(depth), top = (1 << depth) - 1;
    const uint32_t cols = std::min(8u, p.width - bx * 8), rows = std::min(8u, p.height - by * 8);
    const uint32_t mask = (1u << bits) - 1;
    const int levels = std::max(1, int(mask));
    for (uint32_t y = 0; y < rows; ++y) {
        // En rad om 8 pixlar är exakt 'bits' byte.
        uint64_t line = 0;
        if (bits) std::memcpy(&line, reinterpret_cast<const uint8_t*>(words) + size_t(y) * bits, size_t(bits));
        T* row = reinterpret_cast<T*>(dst + ptrdiff_t(by * 8 + y) * stride) + bx * 8;
        for (uint32_t x = 0; x < cols; ++x) {
            const int index = int((line >> (x * bits)) & mask);
            const int add = ends ? (range * index + levels / 2) / levels : slope(gx, gy, scale, int(x), int(y)) + step * index;
            row[x] = T(std::clamp(base + add, 0, top));
        }
    }
}
} // namespace

uint32_t layout(const Header& h, Plane out[4]) {
    const uint32_t sx = h.chroma_shift & 15, sy = h.chroma_shift >> 4;
    if (h.magic != MAGIC || h.version != 1 || !h.width || !h.height || h.width > 16384 || h.height > 16384 ||
        (h.depth != 8 && h.depth != 10 && h.depth != 12) || (h.planes != 3 && h.planes != 4) || sx > 2 || sy > 2 ||
        ((h.flags & HAS_ALPHA) != 0) != (h.planes == 4) || ((h.flags & IS_RGB) && h.chroma_shift)) return 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < h.planes; ++i) {
        const bool chroma = i == 1 || i == 2;
        Plane& p = out[i];
        p.width = chroma ? (h.width + (1u << sx) - 1) >> sx : h.width;
        p.height = chroma ? (h.height + (1u << sy) - 1) >> sy : h.height;
        p.blocks_x = (p.width + 7) / 8;
        p.blocks_y = (p.height + 7) / 8;
        p.groups_x = (p.blocks_x + 2) / 3;
        p.first_group = total;
        total += p.groups_x * p.blocks_y;
    }
    return total;
}

bool encode(Header h, const uint8_t* const data[4], const ptrdiff_t stride[4], int quality, std::vector<uint8_t>& packet) {
    Plane planes[4];
    h.magic = MAGIC;
    h.version = 1;
    const uint32_t groups = layout(h, planes);
    if (!groups) return false;
    const Tuning& q = QUALITY[std::clamp(quality, 1, 4) - 1];

    struct Row { uint32_t plane, by; std::vector<uint32_t> words; };
    std::vector<Row> rows;
    for (uint32_t i = 0; i < h.planes; ++i)
        for (uint32_t by = 0; by < planes[i].blocks_y; ++by) rows.push_back({i, by, {}});
    std::vector<uint32_t> heads(size_t(groups) * 4, 0);

    parallel(uint32_t(rows.size()), [&](uint32_t r) {
        Row& row = rows[r];
        const Plane& p = planes[row.plane];
        row.words.reserve(size_t(p.blocks_x) * 10);
        int px[64];
        for (uint32_t bx = 0; bx < p.blocks_x; ++bx) {
            uint32_t* group = &heads[(size_t(p.first_group) + size_t(row.by) * p.groups_x + bx / 3) * 4];
            if (bx % 3 == 0) group[3] = uint32_t(row.words.size());
            if (h.depth == 8) load_block<uint8_t>(data[row.plane], stride[row.plane], p, bx, row.by, 255, px);
            else load_block<uint16_t>(data[row.plane], stride[row.plane], p, bx, row.by, (1 << h.depth) - 1, px);
            group[bx % 3] = encode_block(px, h.depth, q, row.words);
        }
    });

    size_t words = heads.size();
    std::vector<size_t> at(rows.size());
    for (size_t r = 0; r < rows.size(); ++r) {
        const Plane& p = planes[rows[r].plane];
        at[r] = words;
        for (uint32_t g = 0; g < p.groups_x; ++g) heads[(size_t(p.first_group) + size_t(rows[r].by) * p.groups_x + g) * 4 + 3] += uint32_t(words);
        words += rows[r].words.size();
    }
    words = (words + 3) & ~size_t(3); // hela 16-bytesgrupper
    std::vector<uint32_t> buffer(words, 0);
    std::memcpy(buffer.data(), heads.data(), heads.size() * 4);
    for (size_t r = 0; r < rows.size(); ++r)
        if (!rows[r].words.empty()) std::memcpy(&buffer[at[r]], rows[r].words.data(), rows[r].words.size() * 4);

    const char* raw = reinterpret_cast<const char*>(buffer.data());
    h.raw_size = uint32_t(words * 4);
    h.chunks = (h.raw_size + CHUNK - 1) / CHUNK;
    h.checksum = XXH64(raw, h.raw_size, 0);
    std::vector<std::vector<char>> packed(h.chunks);
    std::vector<uint32_t> sizes(h.chunks);
    parallel(h.chunks, [&](uint32_t i) {
        const uint32_t n = std::min(CHUNK, h.raw_size - i * CHUNK);
        packed[i].resize(size_t(LZ4_compressBound(int(n))));
        const int c = LZ4_compress_default(raw + size_t(i) * CHUNK, packed[i].data(), int(n), int(packed[i].size()));
        const bool worth = c > 0 && uint32_t(c) < n - n / 20; // under 5 % vinst är inte värt uppackningen
        if (!worth) std::memcpy(packed[i].data(), raw + size_t(i) * CHUNK, n);
        packed[i].resize(worth ? size_t(c) : n);
        sizes[i] = worth ? uint32_t(c) : n | STORED;
    });
    packet.resize(sizeof h + sizes.size() * 4);
    std::memcpy(packet.data(), &h, sizeof h);
    std::memcpy(packet.data() + sizeof h, sizes.data(), sizes.size() * 4);
    for (const auto& c : packed) packet.insert(packet.end(), c.begin(), c.end());
    return true;
}

bool is_packet(const uint8_t* packet, size_t size) {
    uint32_t magic = 0;
    if (!packet || size < sizeof(Header)) return false;
    std::memcpy(&magic, packet, 4);
    return magic == MAGIC;
}

bool unpack(const uint8_t* packet, size_t size, Header& h, std::vector<uint8_t>& buffer, bool verify) {
    if (!is_packet(packet, size)) return false;
    std::memcpy(&h, packet, sizeof h);
    Plane planes[4];
    const uint32_t groups = layout(h, planes);
    uint64_t pixels = 0;
    for (uint32_t i = 0; groups && i < h.planes; ++i) pixels += uint64_t(planes[i].blocks_x) * planes[i].blocks_y * 64;
    if (!groups || h.raw_size % 16 || h.raw_size < uint64_t(groups) * 16 || h.raw_size > uint64_t(groups) * 16 + pixels + 16 ||
        h.chunks != (uint64_t(h.raw_size) + CHUNK - 1) / CHUNK || size < sizeof h + size_t(h.chunks) * 4) return false;
    buffer.resize(h.raw_size);
    size_t at = sizeof h + size_t(h.chunks) * 4;
    for (uint32_t i = 0; i < h.chunks; ++i) {
        uint32_t s;
        std::memcpy(&s, packet + sizeof h + size_t(i) * 4, 4);
        const uint32_t n = std::min(CHUNK, h.raw_size - i * CHUNK), len = s & ~STORED;
        if (len > size - at) return false;
        uint8_t* dst = buffer.data() + size_t(i) * CHUNK;
        if (s & STORED) {
            if (len != n) return false;
            std::memcpy(dst, packet + at, n);
        } else if (LZ4_decompress_safe(reinterpret_cast<const char*>(packet + at), reinterpret_cast<char*>(dst), int(len), int(n)) != int(n)) {
            return false;
        }
        at += len;
    }
    return !verify || XXH64(buffer.data(), buffer.size(), 0) == h.checksum;
}

bool decode(const Header& h, const std::vector<uint8_t>& buffer, uint8_t* const data[4], const ptrdiff_t stride[4]) {
    Plane planes[4];
    const uint32_t groups = layout(h, planes);
    if (!groups || buffer.size() < size_t(groups) * 16) return false;
    const uint32_t* words = reinterpret_cast<const uint32_t*>(buffer.data());
    const uint64_t count = buffer.size() / 4;
    std::atomic<bool> ok{true};
    for (uint32_t i = 0; i < h.planes; ++i) {
        const Plane& p = planes[i];
        parallel(p.blocks_y, [&](uint32_t by) {
            for (uint32_t g = 0; g < p.groups_x; ++g) {
                const uint32_t* group = words + (size_t(p.first_group) + size_t(by) * p.groups_x + g) * 4;
                uint64_t at = group[3];
                for (uint32_t k = 0; k < 3 && g * 3 + k < p.blocks_x; ++k) {
                    const uint32_t n = uint32_t(block_bits(group[k])) * 2;
                    if (at + n > count) { ok = false; return; }
                    if (h.depth == 8) store_block<uint8_t>(group[k], words + at, p, g * 3 + k, by, 8, data[i], stride[i]);
                    else store_block<uint16_t>(group[k], words + at, p, g * 3 + k, by, h.depth, data[i], stride[i]);
                    at += n;
                }
            }
        });
    }
    return ok;
}

const char* const FRAGMENT_SHADER = R"(#version 150 core
uniform usamplerBuffer uGroups; // samma buffert, fyra ord åt gången
uniform usamplerBuffer uWords;  // samma buffert, ett ord åt gången
uniform int uFirstGroup, uGroupsX, uSlopeScale, uTop, uWordCount;
uniform float uDivisor;
out vec4 oValue;
const int STEPS[32] = int[32](1,2,3,4,5,6,7,8,10,12,14,16,20,24,28,32,40,48,56,64,80,96,112,128,160,192,256,384,512,1024,2048,0);
int bitsOf(uint head) { int c = int((head >> 17u) & 7u); return c == 7 ? 8 : c; }
int wordAt(int i) { return min(i, uWordCount - 1); }
void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    ivec2 b = p >> 3, i = p & 7;
    int g = b.x / 3, k = b.x - g * 3;
    uvec4 group = texelFetch(uGroups, uFirstGroup + b.y * uGroupsX + g);
    uint head = group[k];
    int at = int(group.w);
    if (k > 0) at += 2 * bitsOf(group.x);
    if (k > 1) at += 2 * bitsOf(group.y);
    int bits = bitsOf(head), index = 0;
    if (bits > 0) {
        int bit = (i.y * 8 + i.x) * bits, shift = bit & 31;
        at += bit >> 5;
        uint v = texelFetch(uWords, wordAt(at)).r >> uint(shift);
        if (shift + bits > 32) v |= texelFetch(uWords, wordAt(at + 1)).r << uint(32 - shift);
        index = int(v & ((1u << uint(bits)) - 1u));
    }
    int value = int(head & 4095u), code = int((head >> 12u) & 31u);
    if (code == 31) {
        int levels = max(1, (1 << bits) - 1);
        value += (int(head >> 20u) * index + levels / 2) / levels;
    } else {
        int gx = int(head << 6u) >> 26, gy = int(head) >> 26;
        value += (((gx * (2 * i.x - 7) + gy * (2 * i.y - 7)) * uSlopeScale) >> 3) + STEPS[code] * index;
    }
    oValue = vec4(float(clamp(value, 0, uTop)) / uDivisor);
}
)";
}
