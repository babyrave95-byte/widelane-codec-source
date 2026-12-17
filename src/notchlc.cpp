#include "notchlc.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <lz4.h>
#include <thread>

namespace notchlc {
namespace {
constexpr size_t PACKET_HEADER = 16, PICTURE_HEADER = 40;
constexpr uint32_t MAGIC = 0x4E4C4331; // "NLC1", lagrat baklänges i filen
constexpr uint32_t MAX_SIDE = 16384, MAX_BUFFER = 1u << 30;

uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint64_t le64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
uint32_t be16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }
int widen(int v) { return v << 4 | v >> 4; } // 8 till 12 bitar, 255 blir 4095

template <class Fn> void parallel(uint32_t count, unsigned threads, Fn&& fn) {
    const unsigned n = std::min(std::max(1u, std::thread::hardware_concurrency()), threads);
    std::atomic<uint32_t> next{0};
    auto work = [&] { for (uint32_t i; (i = next++) < count;) fn(i); };
    std::vector<std::thread> pool;
    for (unsigned i = 1; i < n; ++i) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

// LZF-ström: block med "ZV", typ (0 = opackat, 1 = packat) och storlekar.
bool unpack_lzf(const uint8_t* in, const uint8_t* end, std::vector<uint8_t>& out) {
    size_t at = 0;
    while (at < out.size()) {
        if (end - in < 5 || in[0] != 'Z' || in[1] != 'V' || in[2] > 1) return false;
        const bool packed = in[2] == 1;
        if (packed && end - in < 7) return false;
        const uint32_t stored = be16(in + 3), size = packed ? be16(in + 5) : stored;
        in += packed ? 7 : 5;
        if (size_t(end - in) < stored || out.size() - at < size) return false;
        const uint8_t* stop = in + stored;
        if (!packed) {
            std::memcpy(&out[at], in, size);
        } else {
            uint8_t *const first = out.data(), *d = first + at, *const limit = d + size;
            while (in < stop) {
                const uint32_t code = *in++;
                if (code < 32) {
                    const uint32_t n = code + 1;
                    if (uint32_t(stop - in) < n || uint32_t(limit - d) < n) return false;
                    std::memcpy(d, in, n);
                    d += n; in += n;
                } else {
                    uint32_t n = code >> 5;
                    if (n == 7) { if (in >= stop) return false; n += *in++; }
                    n += 2;
                    if (in >= stop) return false;
                    const size_t back = ((code & 31) << 8 | *in++) + 1;
                    if (size_t(d - first) < back || uint32_t(limit - d) < n) return false;
                    for (; n; --n, ++d) *d = d[-ptrdiff_t(back)];
                }
            }
            if (d != limit) return false;
        }
        in = stop;
        at += size;
    }
    return true;
}

// Fast bitantal ger division med en konstant, vilket är mycket snabbare.
template <int BITS> void luma_row(uint16_t* out, uint32_t columns, uint32_t v, int low, int range) {
    constexpr int top = (1 << BITS) - 1;
    for (uint32_t k = 0; k < columns; ++k, v >>= BITS)
        out[k] = uint16_t(std::clamp(low + (range * int(v & uint32_t(top)) + top - 1) / top, 0, 4095));
}

struct Ramp { // två färger och 2-bitars index
    int cb[4], cr[4];
    uint32_t index;
    explicit Ramp(const uint8_t* p) : index(le32(p + 4)) {
        const int b0 = widen(p[0]), r0 = widen(p[1]), b1 = widen(p[2]), r1 = widen(p[3]);
        for (int i = 0; i < 4; ++i) {
            cb[i] = (b0 * (3 - i) + b1 * i + 2) / 3;
            cr[i] = (r0 * (3 - i) + r1 * i + 2) / 3;
        }
    }
};
}

bool unpack(const uint8_t* packet, size_t size, Picture& p, std::vector<uint8_t>& buffer) {
    if (!packet || size <= PACKET_HEADER || le32(packet) != MAGIC) return false;
    const uint32_t raw = le32(packet + 4), format = le32(packet + 12);
    if (raw < PICTURE_HEADER || raw > MAX_BUFFER) return false;
    const uint8_t* body = packet + PACKET_HEADER;
    const size_t left = size - PACKET_HEADER;
    if (raw / 255 > left) return false; // kan inte packas så hårt: skadat huvud
    buffer.resize(raw);
    if (format == 0) {
        if (!unpack_lzf(body, body + left, buffer)) return false;
    } else if (format == 1) {
        if (left > size_t(LZ4_MAX_INPUT_SIZE) ||
            LZ4_decompress_safe(reinterpret_cast<const char*>(body), reinterpret_cast<char*>(buffer.data()), int(left), int(raw)) != int(raw)) return false;
    } else if (format == 2) {
        if (left < raw) return false;
        std::memcpy(buffer.data(), body, raw);
    } else {
        return false;
    }

    const uint8_t* h = buffer.data();
    p = {};
    p.width = le32(h);
    p.height = le32(h + 4);
    if (!p.width || !p.height || p.width > MAX_SIDE || p.height > MAX_SIDE) return false;
    // Platserna anges i 32-bitarsord, utom storleken på Y-data och slutet som är i byte.
    uint64_t word[5];
    const int field[5] = {8, 12, 16, 20, 28};
    for (int i = 0; i < 5; ++i) if ((word[i] = uint64_t(le32(h + field[i])) * 4) >= raw) return false;
    const uint32_t luma_size = le32(h + 24), end = le32(h + 36);
    if (end > raw || end <= luma_size) return false;
    p.end = end;
    p.luma_rows = PICTURE_HEADER;
    p.chroma_tiles = uint32_t(word[0]);
    p.luma_blocks = uint32_t(word[1]);
    p.alpha_tiles = uint32_t(word[2]);
    p.chroma_data = uint32_t(word[3]);
    p.luma_data = end - luma_size;
    if (p.luma_data <= word[4] || word[3] + word[4] > end) return false;
    p.alpha_data = uint32_t(word[3] + word[4]);
    p.has_alpha = p.luma_data - uint32_t(word[4]) != p.alpha_tiles;

    const uint64_t bx = (p.width + 3) / 4, by = (p.height + 3) / 4, tiles = uint64_t((p.width + 15) / 16) * ((p.height + 15) / 16);
    return p.luma_rows + by * 4 <= raw && p.luma_blocks + bx * by * 4 <= raw && p.chroma_tiles + tiles * 4 <= raw &&
           (!p.has_alpha || p.alpha_tiles + tiles * 8 <= raw);
}

bool decode(const Picture& p, const std::vector<uint8_t>& buffer, uint8_t* const data[4], const ptrdiff_t stride[4]) {
    const uint8_t* const b = buffer.data();
    const uint64_t total = buffer.size();
    const uint32_t tiles_x = (p.width + 15) / 16, blocks_x = (p.width + 3) / 4;
    const bool alpha = p.has_alpha && data[3];
    std::atomic<bool> ok{true};
    auto line = [&](int plane, uint32_t y) { return reinterpret_cast<uint16_t*>(data[plane] + ptrdiff_t(y) * stride[plane]); };

    // En remsa är 16 rader. Alla remsor är oberoende av varandra.
    // En tråd drar minst ström och räcker till och med HD. 4K får tre.
    const unsigned threads = std::min(8u, 1 + unsigned(uint64_t(p.width) * p.height / 4000000));
    parallel((p.height + 15) / 16, threads, [&](uint32_t strip) {
        const uint32_t top = strip * 16, bottom = std::min(top + 16, p.height);

        for (uint32_t y = top; y < bottom; y += 4) {
            const uint64_t start = uint64_t(p.luma_data) + le32(b + p.luma_rows + size_t(y) / 4 * 4);
            uint64_t bit = start * 8;
            const uint8_t* block = b + p.luma_blocks + size_t(y / 4) * blocks_x * 4;
            const uint32_t rows = std::min(4u, p.height - y);
            uint16_t* out[4];
            for (uint32_t i = 0; i < rows; ++i) out[i] = line(0, y + i);
            for (uint32_t x = 0; x < p.width; x += 4, block += 4) {
                const uint32_t item = le32(block);
                const int low = int(item & 4095), range = int(item >> 12 & 4095) - low;
                const uint32_t columns = std::min(4u, p.width - x);
                if (range == 0) { // enfärgat: hoppa över indexen
                    for (uint32_t i = 0; i < 4; ++i) bit += 4 * ((item >> (24 + 2 * i) & 3) + 1);
                    if ((bit + 7) / 8 > total) { ok = false; return; }
                    for (uint32_t i = 0; i < rows; ++i) for (uint32_t k = 0; k < columns; ++k) out[i][x + k] = uint16_t(low);
                    continue;
                }
                for (uint32_t i = 0; i < 4; ++i) {
                    const uint32_t bits = (item >> (24 + 2 * i) & 3) + 1;
                    const uint64_t at = bit >> 3;
                    if (at + 4 > total && (bit + 4 * bits + 7) / 8 > total) { ok = false; return; }
                    uint32_t v = 0;
                    if (at + 4 <= total) v = le32(b + at); else std::memcpy(&v, b + at, size_t(total - at));
                    v >>= bit & 7;
                    bit += 4 * bits;
                    if (i >= rows) continue;
                    switch (bits) {
                        case 1: luma_row<1>(out[i] + x, columns, v, low, range); break;
                        case 2: luma_row<2>(out[i] + x, columns, v, low, range); break;
                        case 3: luma_row<3>(out[i] + x, columns, v, low, range); break;
                        default: luma_row<4>(out[i] + x, columns, v, low, range); break;
                    }
                }
            }
        }

        for (uint32_t tx = 0; tx < tiles_x; ++tx) {
            const size_t tile = size_t(strip) * tiles_x + tx;
            const uint32_t left = tx * 16;
            uint16_t cb[256], cr[256], a[256]; // rutan byggs här och kopieras sedan, beskuren mot bildkanten
            auto fill = [](uint16_t* plane, uint32_t x, uint32_t y, uint32_t side, int value) {
                uint16_t* d = plane + y * 16 + x;
                if (side == 1) { *d = uint16_t(value); return; }
                for (uint32_t r = 0; r < side; ++r, d += 16) for (uint32_t c = 0; c < side; ++c) d[c] = uint16_t(value);
            };
            auto copy = [&](int plane, const uint16_t* from) {
                if (p.width - left >= 16) for (uint32_t y = top; y < bottom; ++y, from += 16) std::memcpy(line(plane, y) + left, from, 32);
                else for (uint32_t y = top; y < bottom; ++y, from += 16) std::memcpy(line(plane, y) + left, from, size_t(p.width - left) * 2);
            };

            uint64_t at = uint64_t(p.chroma_data) + uint64_t(le32(b + p.chroma_tiles + tile * 4)) * 4;
            if (at + 4 > total) { ok = false; return; }
            const uint32_t whole = le16(b + at), split = le16(b + at + 2);
            at += 4;
            auto block = [&](uint32_t x, uint32_t y, uint32_t side) {
                if (at + 8 > total) { ok = false; return; }
                Ramp ramp(b + at);
                at += 8;
                if (ramp.cb[0] == ramp.cb[3] && ramp.cr[0] == ramp.cr[3]) { // enfärgat
                    fill(cb, x, y, side * 4, ramp.cb[0]);
                    fill(cr, x, y, side * 4, ramp.cr[0]);
                    return;
                }
                for (uint32_t i = 0; i < 16; ++i, ramp.index >>= 2) {
                    fill(cb, x + i % 4 * side, y + i / 4 * side, side, ramp.cb[ramp.index & 3]);
                    fill(cr, x + i % 4 * side, y + i / 4 * side, side, ramp.cr[ramp.index & 3]);
                }
            };
            if (!whole && !split) {
                block(0, 0, 4);
            } else {
                for (uint32_t q = 0; q < 4; ++q) {
                    const uint32_t x = q % 2 * 8, y = q / 2 * 8;
                    if (whole >> q & 1) block(x, y, 2);
                    else if (split) for (uint32_t i = 0; i < 4; ++i) block(x + i % 2 * 4, y + i / 2 * 4, 1);
                    else { fill(cb, x, y, 8, 0); fill(cr, x, y, 8, 0); }
                }
            }
            copy(1, cb);
            copy(2, cr);

            if (!alpha) continue;
            uint32_t kinds = le32(b + p.alpha_tiles + tile * 8);
            uint64_t from = uint64_t(p.alpha_data) + uint64_t(le32(b + p.alpha_tiles + tile * 8 + 4)) * 4;
            if (kinds == 0 || kinds == 0x55555555u) { // helt genomskinlig eller täckande
                fill(a, 0, 0, 16, kinds ? 4095 : 0);
                copy(3, a);
                continue;
            }
            for (uint32_t i = 0; i < 16; ++i, kinds >>= 2) {
                const uint32_t x = i % 4 * 4, y = i / 4 * 4;
                if ((kinds & 3) < 2) { fill(a, x, y, 4, kinds & 1 ? 4095 : 0); continue; }
                if ((kinds & 3) == 3 || from + 8 > total) { ok = false; return; }
                uint64_t v = le64(b + from);
                from += 8;
                const int a0 = widen(int(v & 255)), a1 = widen(int(v >> 8 & 255));
                v >>= 16;
                for (uint32_t k = 0; k < 16; ++k, v >>= 3) {
                    const int s = int(v & 7);
                    fill(a, x + k % 4, y + k / 4, 1, (a0 * (7 - s) + a1 * s + 6) / 7);
                }
            }
            copy(3, a);
        }
    });
    return ok;
}
}
