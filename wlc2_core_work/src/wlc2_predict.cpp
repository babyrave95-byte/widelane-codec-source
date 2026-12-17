#include "wlc2_predict.h"
#ifdef WLC2_ENABLE_LZ4
#include <algorithm>
#include <atomic>
#include <cstring>
#include <thread>
#include <utility>
#include <lz4.h>

namespace wlc2fmt {
namespace {
constexpr size_t LANES = 4, DEPTH = 16, BLOCK = LANES * DEPTH; // 64 värden per bitbredd
constexpr size_t SLICE_BYTES = 256 * 1024;
enum : uint8_t { RAW = 0, PACKED = 1, PACKED_LZ4 = 2, RAW_LZ4 = 3 };
enum : uint8_t { LEFT = 0, UP = 1, GRADIENT = 2 };

struct Slice { size_t offset; uint32_t row_bytes, rows; };
struct Layout { std::vector<Slice> slices; size_t step = 1, sample = 2, total = 0; };

bool make_layout(const Stream& v, Layout& l) {
    switch (v.pixel) {
        case Pixel::RGB8:  l.step = 3; l.sample = 1; break;
        case Pixel::RGBA8: l.step = 4; l.sample = 1; break;
        case Pixel::YUV420P8: case Pixel::YUV422P8: case Pixel::YUV444P8: l.sample = 1; break;
        default: break;
    }
    for (const auto& p : v.planes) {
        if (!p.row_bytes || !p.height || p.row_bytes % l.sample) return false;
        const uint32_t rows = uint32_t(std::max<size_t>(1, SLICE_BYTES / p.row_bytes));
        for (uint32_t y = 0; y < p.height; y += rows) {
            const uint32_t n = std::min(rows, p.height - y);
            l.slices.push_back({l.total, p.row_bytes, n});
            l.total += size_t(p.row_bytes) * n;
        }
    }
    return !l.slices.empty();
}

// Kör fn(i) för alla skivor på några få trådar.
template <class Fn> void parallel(size_t count, unsigned max_threads, Fn&& fn) {
    const unsigned n = unsigned(std::min<size_t>(std::min(max_threads, std::max(1u, std::thread::hardware_concurrency())), count));
    std::atomic<size_t> next{0};
    auto work = [&] { for (size_t i; (i = next.fetch_add(1)) < count;) fn(i); };
    std::vector<std::thread> pool;
    for (unsigned t = 1; t < n; ++t) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

inline int width_of(uint32_t v) { int w = 0; while (v) { ++w; v >>= 1; } return w; }

// Bitpackning: 4 parallella banor à 16 värden ger exakt W ord per bana. Kompilatorn gör detta till SIMD.
template <int W> void pack(const uint16_t* in, uint16_t* out) {
    if constexpr (W == 0) return;
    else {
        std::memset(out, 0, size_t(W) * LANES * 2);
        for (int i = 0; i < int(DEPTH); ++i) {
            const int bit = i * W, word = bit / 16, shift = bit % 16;
            for (size_t k = 0; k < LANES; ++k) out[size_t(word) * LANES + k] |= uint16_t(in[size_t(i) * LANES + k] << shift);
            if (shift + W > 16)
                for (size_t k = 0; k < LANES; ++k) out[size_t(word + 1) * LANES + k] |= uint16_t(in[size_t(i) * LANES + k] >> (16 - shift));
        }
    }
}
template <int W, int I> inline void unpack_row(const uint16_t* in, uint16_t* out) {
    constexpr int bit = I * W, word = bit / 16, shift = bit % 16;
    constexpr uint16_t mask = uint16_t((1u << W) - 1);
    for (size_t k = 0; k < LANES; ++k) {
        uint32_t v = uint32_t(in[size_t(word) * LANES + k]) >> shift;
        if constexpr (shift + W > 16) v |= uint32_t(in[size_t(word + 1) * LANES + k]) << (16 - shift);
        out[size_t(I) * LANES + k] = uint16_t(v & mask);
    }
}
template <int W, int... I> inline void unpack_all(const uint16_t* in, uint16_t* out, std::integer_sequence<int, I...>) {
    (unpack_row<W, I>(in, out), ...);
}
template <int W> void unpack(const uint16_t* in, uint16_t* out) {
    if constexpr (W == 0) std::memset(out, 0, BLOCK * 2);
    else unpack_all<W>(in, out, std::make_integer_sequence<int, DEPTH>{});
}
using Fn = void (*)(const uint16_t*, uint16_t*);
template <int... W> constexpr Fn pick_pack(int w, std::integer_sequence<int, W...>) { constexpr Fn t[] = {pack<W>...}; return t[w]; }
template <int... W> constexpr Fn pick_unpack(int w, std::integer_sequence<int, W...>) { constexpr Fn t[] = {unpack<W>...}; return t[w]; }
using Widths = std::make_integer_sequence<int, 17>;

template <class T> inline uint16_t zigzag(T v) {
    using S = std::make_signed_t<T>;
    const S s = S(v);
    return T(T(T(v) << 1) ^ T(s < 0 ? T(~T(0)) : T(0)));
}
template <class T> inline T unzigzag(uint16_t v) { return T(T(v >> 1) ^ T(0 - (v & 1))); }

// Skivans format: en prediktor per rad, en bitbredd per block, sedan packade block.
template <class T> void encode_rows(const uint8_t* src, const Slice& s, size_t step, std::vector<uint8_t>& out) {
    const size_t n = s.row_bytes / sizeof(T), blocks = (n + BLOCK - 1) / BLOCK;
    const size_t head = s.rows * (1 + blocks);
    out.assign(head + s.rows * blocks * BLOCK * 2, 0);
    uint8_t* body = out.data() + head;
    std::vector<T> cur(n), prev(n, 0);
    std::vector<uint16_t> res[3];
    for (auto& r : res) r.assign(blocks * BLOCK, 0);
    for (uint32_t y = 0; y < s.rows; ++y) {
        std::memcpy(cur.data(), src + size_t(y) * s.row_bytes, s.row_bytes);
        size_t best = 0, best_bits = SIZE_MAX;
        for (int mode = LEFT; mode <= (y ? GRADIENT : LEFT); ++mode) {
            uint16_t* r = res[mode].data();
            if (mode == LEFT)     for (size_t x = 0; x < n; ++x) r[x] = zigzag<T>(T(cur[x] - (x >= step ? cur[x - step] : T(0))));
            else if (mode == UP)  for (size_t x = 0; x < n; ++x) r[x] = zigzag<T>(T(cur[x] - prev[x]));
            else for (size_t x = 0; x < n; ++x)
                r[x] = zigzag<T>(T(T(cur[x] - prev[x]) - (x >= step ? T(cur[x - step] - prev[x - step]) : T(0))));
            size_t bits = 0;
            for (size_t b = 0; b < blocks; ++b) {
                uint16_t any = 0;
                for (size_t i = 0; i < BLOCK; ++i) any |= r[b * BLOCK + i];
                bits += size_t(width_of(any));
            }
            if (bits < best_bits || (mode == UP && bits == best_bits)) { best_bits = bits; best = size_t(mode); } // UP är snabbast att avkoda
        }
        out[y] = uint8_t(best);
        for (size_t b = 0; b < blocks; ++b) {
            const uint16_t* r = res[best].data() + b * BLOCK;
            uint16_t any = 0;
            for (size_t i = 0; i < BLOCK; ++i) any |= r[i];
            const int w = width_of(any);
            out[s.rows + size_t(y) * blocks + b] = uint8_t(w);
            uint16_t tmp[BLOCK];
            pick_pack(w, Widths{})(r, tmp);
            std::memcpy(body, tmp, size_t(w) * LANES * 2);
            body += size_t(w) * LANES * 2;
        }
        cur.swap(prev);
    }
    out.resize(size_t(body - out.data()));
}

template <class T> bool decode_rows(const uint8_t* in, size_t size, const Slice& s, size_t step, uint8_t* dst) {
    const size_t n = s.row_bytes / sizeof(T), blocks = (n + BLOCK - 1) / BLOCK;
    const size_t head = s.rows * (1 + blocks);
    if (size < head) return false;
    const uint8_t *body = in + head, *end = in + size;
    thread_local std::vector<uint16_t> res;
    thread_local std::vector<T> a, b;
    res.resize(blocks * BLOCK);
    a.assign(n, 0);
    b.assign(n, 0);
    T *cur = a.data(), *prev = b.data();
    for (uint32_t y = 0; y < s.rows; ++y) {
        for (size_t k = 0; k < blocks; ++k) {
            const int w = in[s.rows + size_t(y) * blocks + k];
            const size_t bytes = size_t(w) * LANES * 2;
            if (w > 16 || size_t(end - body) < bytes) return false;
            uint16_t tmp[BLOCK];
            std::memcpy(tmp, body, bytes);
            pick_unpack(w, Widths{})(tmp, res.data() + k * BLOCK);
            body += bytes;
        }
        const uint16_t* r = res.data();
        const uint8_t mode = in[y];
        if (mode == UP) {
            for (size_t x = 0; x < n; ++x) cur[x] = T(prev[x] + unzigzag<T>(r[x]));
        } else if (mode == LEFT || mode == GRADIENT) {
            for (size_t x = 0; x < n; ++x) cur[x] = unzigzag<T>(r[x]);
            if (step == 1) { T sum = 0; for (size_t x = 0; x < n; ++x) cur[x] = sum = T(sum + cur[x]); }
            else for (size_t x = step; x < n; ++x) cur[x] = T(cur[x] + cur[x - step]);
            if (mode == GRADIENT) for (size_t x = 0; x < n; ++x) cur[x] = T(cur[x] + prev[x]);
        } else return false;
        std::memcpy(dst + size_t(y) * s.row_bytes, cur, s.row_bytes);
        std::swap(cur, prev);
    }
    return body == end;
}

void put32(std::vector<uint8_t>& o, size_t at, uint32_t v) { for (int i = 0; i < 4; ++i) o[at + size_t(i)] = uint8_t(v >> (8 * i)); }
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }

bool lz4(const uint8_t* in, size_t n, std::vector<uint8_t>& out) {
    out.resize(size_t(LZ4_compressBound(int(n))));
    const int r = LZ4_compress_default(reinterpret_cast<const char*>(in), reinterpret_cast<char*>(out.data()), int(n), int(out.size()));
    out.resize(size_t(std::max(0, r)));
    return r > 0;
}
} // namespace

// Layout: antal skivor (u32), sedan per skiva [lagrad storlek u32, packad storlek u32, typ u8], sedan data.
bool predict_encode(const Stream& v, const std::vector<uint8_t>& raw, std::vector<uint8_t>& out) {
    Layout l;
    if (!make_layout(v, l) || l.total != raw.size()) return false;
    const size_t count = l.slices.size();
    struct Result { uint8_t type = RAW; uint32_t packed = 0; std::vector<uint8_t> data; };
    std::vector<Result> res(count);
    parallel(count, 16, [&](size_t i) {
        const Slice& s = l.slices[i];
        const uint8_t* src = raw.data() + s.offset;
        const size_t n = size_t(s.row_bytes) * s.rows;
        Result& r = res[i];
        std::vector<uint8_t> packed, tmp;
        if (l.sample == 1) encode_rows<uint8_t>(src, s, l.step, packed); else encode_rows<uint16_t>(src, s, l.step, packed);
        r.packed = uint32_t(packed.size());
        // Välj det minsta, men ta bara LZ4-steget när det ger minst 3 %.
        size_t best = n;
        if (packed.size() < best) { best = packed.size(); r.type = PACKED; }
        if (lz4(packed.data(), packed.size(), tmp) && tmp.size() < best * 97 / 100) { best = tmp.size(); r.type = PACKED_LZ4; r.data.swap(tmp); }
        if (lz4(src, n, tmp) && tmp.size() < best * 97 / 100) { r.type = RAW_LZ4; r.data.swap(tmp); }
        if (r.type == RAW) r.data.assign(src, src + n);
        else if (r.type == PACKED) r.data.swap(packed);
    });
    out.assign(4 + count * 9, 0);
    put32(out, 0, uint32_t(count));
    for (size_t i = 0; i < count; ++i) {
        put32(out, 4 + i * 9, uint32_t(res[i].data.size()));
        put32(out, 8 + i * 9, res[i].packed);
        out[12 + i * 9] = res[i].type;
        out.insert(out.end(), res[i].data.begin(), res[i].data.end());
    }
    return true;
}

bool predict_decode(const Stream& v, const uint8_t* data, size_t size, std::vector<uint8_t>& raw, size_t raw_size) {
    Layout l;
    if (!make_layout(v, l) || l.total != raw_size || size < 4) return false;
    const size_t count = l.slices.size();
    if (get32(data) != count || size < 4 + count * 9) return false;
    std::vector<size_t> at(count + 1);
    at[0] = 4 + count * 9;
    for (size_t i = 0; i < count; ++i) {
        const size_t n = get32(data + 4 + i * 9);
        if (n > size - at[i]) return false;
        at[i + 1] = at[i] + n;
    }
    if (at[count] != size) return false;
    raw.resize(raw_size);
    std::atomic<bool> ok{true};
    parallel(count, 4, [&](size_t i) {
        const Slice& s = l.slices[i];
        const size_t n = size_t(s.row_bytes) * s.rows;
        const uint8_t *src = data + at[i], type = data[12 + i * 9];
        size_t len = at[i + 1] - at[i];
        uint8_t* dst = raw.data() + s.offset;
        auto unlz4 = [&](uint8_t* to, size_t want) {
            return LZ4_decompress_safe(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(to), int(len), int(want)) == int(want);
        };
        bool good = false;
        thread_local std::vector<uint8_t> tmp;
        if (type == RAW) { if ((good = len == n)) std::memcpy(dst, src, n); }
        else if (type == RAW_LZ4) good = unlz4(dst, n);
        else if (type == PACKED || type == PACKED_LZ4) {
            good = true;
            if (type == PACKED_LZ4) {
                const size_t want = get32(data + 8 + i * 9);
                good = want > 0 && want <= n * 2 + 65536;
                if (good) { tmp.resize(want); good = unlz4(tmp.data(), want); src = tmp.data(); len = want; }
            }
            if (good) good = l.sample == 1 ? decode_rows<uint8_t>(src, len, s, l.step, dst) : decode_rows<uint16_t>(src, len, s, l.step, dst);
        }
        if (!good) ok = false;
    });
    return ok;
}
}
#endif
