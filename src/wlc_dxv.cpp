#include "wlc_dxv.h"
#include "rgbcx.h"
#include <algorithm>
#include <cstring>
#include <mutex>
#include <thread>

namespace wlcdxv {
namespace {

using Bytes = std::vector<uint8_t>;

uint16_t rd16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
void put8(Bytes& o, size_t v) { o.push_back(uint8_t(v)); }
void put16(Bytes& o, size_t v) { put8(o, v); put8(o, v >> 8); }
void put32(Bytes& o, size_t v) { put16(o, v); put16(o, v >> 16); }
void put(Bytes& o, const uint8_t* p, size_t n) { o.insert(o.end(), p, p + n); }
void set32(Bytes& o, size_t at, size_t v) { for (int i = 0; i < 4; ++i) o[at + i] = uint8_t(v >> (8 * i)); }

// En längd: en byte, och är den 255 följer 16-bitarstal tills ett är mindre än 65535.
void put_length(Bytes& o, size_t v) {
    if (v < 255) { put8(o, v); return; }
    put8(o, 255);
    for (v -= 255; v >= 0xFFFF; v -= 0xFFFF) put16(o, 0xFFFF);
    put16(o, v);
}

template <class F> void parallel(uint32_t rows, F work) {
    const uint32_t threads = std::min(std::max(1u, std::thread::hardware_concurrency()), rows);
    const uint32_t step = (rows + threads - 1) / threads;
    std::vector<std::thread> pool;
    for (uint32_t y = step; y < rows; y += step) pool.emplace_back(work, y, std::min(rows, y + step));
    work(0, std::min(rows, step));
    for (auto& t : pool) t.join();
}

// Senaste plats (blocknummer + 1) för ett värde.
class Recent {
public:
    Recent() : at_(size_t(1) << BITS, 0) {}
    uint32_t swap(uint64_t value, uint32_t block) {
        uint32_t& slot = at_[(value * 0x9E3779B97F4A7C15ull) >> (64 - BITS)];
        const uint32_t old = slot;
        slot = block + 1;
        return old;
    }
private:
    static constexpr int BITS = 16;
    std::vector<uint32_t> at_;
};

// ---------------------------------------------------------------- DXT1 och DXT5

// Tvåbitars koder, 16 i taget i ett 32-bitarsord som ligger före de data som koderna hör till.
class Ops {
public:
    explicit Ops(Bytes& out) : out_(out) {}
    void put(uint32_t op) {
        if (n_ == 16) n_ = 0;
        if (n_ == 0) { word_ = out_.size(); put32(out_, 0); }
        out_[word_ + n_ / 4] |= uint8_t(op << (n_ % 4 * 2));
        ++n_;
    }
private:
    Bytes& out_;
    size_t word_ = 0;
    unsigned n_ = 0;
};

constexpr uint32_t MAX_BACK = 0xFFFF + 0x102;

void put_back(Bytes& out, Ops& ops, uint32_t back) {
    if (back == 1) { ops.put(1); return; }
    if (back < 0x102) { ops.put(2); put8(out, back - 2); return; }
    ops.put(3);
    put16(out, back - 0x102);
}

void pack_dxt(const Bytes& tex, bool alpha, Bytes& out) {
    const size_t size = alpha ? 16 : 8, color = alpha ? 8 : 0;
    const uint32_t count = uint32_t(tex.size() / size);
    const uint8_t* t = tex.data();
    Recent alphas, pairs, ends, luts;
    Ops ops(out);
    put(out, t, size);
    pairs.swap(rd64(t + color), 0);
    ends.swap(rd32(t + color), 0);
    luts.swap(rd32(t + color + 4), 0);
    if (alpha) alphas.swap(rd64(t), 0);

    // Antal block i rad som är lika det föregående.
    std::vector<uint32_t> same, same_alpha;
    if (alpha) {
        same.assign(size_t(count) + 1, 0);
        same_alpha.assign(size_t(count) + 1, 0);
        for (uint32_t i = count - 1; i > 0; --i) {
            const uint8_t* b = t + i * size;
            if (rd64(b) == rd64(b - size)) {
                same_alpha[i] = same_alpha[i + 1] + 1;
                if (rd64(b + 8) == rd64(b - size + 8)) same[i] = same[i + 1] + 1;
            }
        }
    }
    uint32_t run = 0;
    for (uint32_t i = 1; i < count; ++i) {
        const uint8_t* b = t + i * size;
        if (alpha) {
            const uint32_t seen = alphas.swap(rd64(b), i);
            if (run) {
                --run;
            } else if (same[i]) {
                ops.put(0);
                put_length(out, same[i] - 1);
                i += same[i] - 1;
                continue;
            } else if (same_alpha[i]) {
                // Alfan upprepas men inte färgen. Sluta där hela block börjar upprepas, för det packas tätare.
                uint32_t n = 1;
                while (n < same_alpha[i] && same[i + n] < 8) ++n;
                ops.put(1);
                put_length(out, n - 1);
                run = n - 1;
            } else if (seen && i - (seen - 1) >= 2 && i - (seen - 1) - 2 <= 0xFFFF && rd64(t + (seen - 1) * size) == rd64(b)) {
                ops.put(2);
                put16(out, i - (seen - 1) - 2);
            } else {
                ops.put(3);
                put(out, b, 8);
            }
        }
        const uint8_t* c = b + color;
        auto back = [&](uint32_t seen, size_t at, size_t n) -> uint32_t {
            if (!std::memcmp(c + at, c + at - size, n)) return 1;
            if (!seen) return 0;
            const uint32_t d = i - (seen - 1);
            return d <= MAX_BACK && !std::memcmp(c + at, c + at - d * size, n) ? d : 0;
        };
        const uint32_t pair = back(pairs.swap(rd64(c), i), 0, 8);
        const uint32_t end = back(ends.swap(rd32(c), i), 0, 4);
        const uint32_t lut = back(luts.swap(rd32(c + 4), i), 4, 4);
        if (pair) { put_back(out, ops, pair); continue; }
        ops.put(0);
        if (end) put_back(out, ops, end); else { ops.put(0); put(out, c, 4); }
        if (lut) put_back(out, ops, lut); else { ops.put(0); put(out, c + 4, 4); }
    }
}

// ---------------------------------------------------------------- YCG6 och YG10

uint32_t rd24(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16; }

// En följd av BC4-block. Varje block är två ändvärden och två halvor med index.
// Tabellerna måste uppdateras exakt som i avkodaren, annars pekar de på olika block.
class Bc4Packer {
public:
    Bc4Packer(const uint8_t* tex, size_t first, size_t stride, uint32_t count)
        : tex_(tex), first_(first), stride_(stride), count_(count), same_(size_t(count) + 1, 0) {
        std::fill(std::begin(ends_), std::end(ends_), -1);
        std::fill(std::begin(halves_), std::end(halves_), -1);
        for (uint32_t i = count - 1; i > 0; --i)
            if (rd64(at(i)) == rd64(at(i - 1))) same_[i] = same_[i + 1] + 1;
        remember_ends(0);
        remember_half(0);
        whole_.swap(rd64(at(0)), 0);
        lut_.swap(rd64(at(0)) >> 16, 0);
    }
    std::vector<uint8_t> ops;

    void block(uint32_t i, Bytes& out) {
        const uint8_t* b = at(i);
        const uint32_t whole = whole_.swap(rd64(b), i), lut = lut_.swap(rd64(b) >> 16, i);
        if (run_) { --run_; return; }
        if (same_[i] >= 4) {
            ops.push_back(0);
            put_length(out, same_[i] - 4);
            run_ = same_[i] - 1;
            return;
        }
        if (same_[i]) { ops.push_back(1); return; }
        if (whole && in_reach(whole, i) && rd64(at(whole - 1)) == rd64(b)) {
            ops.push_back(2);
            put16(out, i - whole);
            remember_ends(i);
            remember_half(i);
            return;
        }
        const uint8_t he = hash(rd16(b)), lo = hash(rd24(b + 2)), hi = hash(rd24(b + 5));
        // Ändvärdena: 0 = nya, 1 = ur tabellen, 2 = samma som föregående block.
        const int e = rd16(b) == rd16(at(i - 1)) ? 2 : ends_[he] >= 0 && rd16(at(uint32_t(ends_[he]))) == rd16(b) ? 1 : 0;
        const bool lo_known = halves_[lo] >= 0 && rd24(at(uint32_t(halves_[lo])) + 2) == rd24(b + 2);
        const bool hi_known = halves_[hi] >= 0 && rd24(at(uint32_t(halves_[hi])) + 2) == rd24(b + 5);
        const bool far = lut && in_reach(lut, i) && !std::memcmp(at(lut - 1) + 2, b + 2, 6);
        // Indexen: 0 = nya, 1 = första halvan ur tabellen, 2 = andra halvan, 3 = båda, 4 = båda ur ett tidigare block.
        const int s = lo_known && hi_known ? 3 : far ? 4 : lo_known ? 1 : hi_known ? 2 : 0;
        static const uint8_t code[3][5] = {{3, 4, 5, 6, 7}, {8, 9, 10, 11, 12}, {13, 14, 15, 16, 17}};
        ops.push_back(code[e][s]);
        if (e == 1) put8(out, he);
        if (e == 0 && s == 4) put16(out, i - lut); // här står avståndet före ändvärdena
        if (s == 1 || s == 3) put8(out, lo);
        if (s == 2 || s == 3) put8(out, hi);
        if (e == 0) put(out, b, 2);
        if (e != 0 && s == 4) put16(out, i - lut);
        if (s == 0 || s == 2) put(out, b + 2, 3);
        if (s == 0 || s == 1) put(out, b + 5, 3);
        if (e == 0) remember_ends(i);
        const bool halves = e == 0 ? (s == 0 || s == 2 || s == 4) : s != 3;
        if (halves) remember_half(i);
    }

private:
    const uint8_t* at(uint32_t i) const { return tex_ + first_ + i * stride_; }
    static uint8_t hash(uint32_t v) { return uint8_t((0x9E3779B1u * v) >> 24); }
    static bool in_reach(uint32_t seen, uint32_t i) { return i - seen <= 0xFFFF; }
    void remember_ends(uint32_t i) { ends_[hash(rd16(at(i)))] = int64_t(i); }
    void remember_half(uint32_t i) { halves_[hash(rd24(at(i) + 2))] = int64_t(i); }

    const uint8_t* tex_;
    size_t first_, stride_;
    uint32_t count_, run_ = 0;
    std::vector<uint32_t> same_;
    int64_t ends_[256], halves_[256];
    Recent whole_, lut_;
};

void put_ops(Bytes& out, const std::vector<uint8_t>& ops) {
    if (!ops.empty() && std::all_of(ops.begin(), ops.end(), [&](uint8_t v) { return v == ops[0]; })) {
        put8(out, 1);
        put8(out, ops[0]);
        return;
    }
    put8(out, 0); // okomprimerade koder
    put(out, ops.data(), ops.size());
}

// En textur med ett eller två BC4-block per 4x4 bildpunkter. Ger antalet koder i den längsta följden.
size_t pack_bc4(const Bytes& tex, bool two, Bytes& out) {
    const size_t stride = two ? 16 : 8;
    const uint32_t count = uint32_t(tex.size() / stride);
    const size_t start = out.size();
    put32(out, 0);
    put32(out, 0);
    if (two) put32(out, 0);
    put(out, tex.data(), stride);
    Bc4Packer a(tex.data(), 0, stride, count);
    if (two) {
        Bc4Packer b(tex.data(), 8, stride, count);
        for (uint32_t i = 1; i < count; ++i) { a.block(i, out); b.block(i, out); }
        set32(out, start, out.size() - start);
        set32(out, start + 4, a.ops.size());
        set32(out, start + 8, b.ops.size());
        put_ops(out, a.ops);
        put_ops(out, b.ops);
        return std::max(a.ops.size(), b.ops.size());
    }
    for (uint32_t i = 1; i < count; ++i) a.block(i, out);
    set32(out, start, out.size() - start);
    set32(out, start + 4, a.ops.size());
    put_ops(out, a.ops);
    return a.ops.size();
}

uint8_t clamp8(int v) { return uint8_t(std::clamp(v, 0, 255)); }

} // namespace

bool encode_frame(const uint8_t* rgba, size_t stride, uint32_t width, uint32_t height,
                  Texture texture, Bytes& packet) {
    static std::once_flag once;
    std::call_once(once, [] { rgbcx::init(); });
    if (!rgba || !width || !height || width > 16384 || height > 16384) return false;

    // Resolume visar bara bilder som är utfyllda till jämna 16 bildpunkter.
    const uint32_t w = (width + 15) & ~15u, h = (height + 15) & ~15u;
    const uint32_t bw = w / 4, bh = h / 4;
    const bool hq = texture == Texture::YCG6 || texture == Texture::YG10;
    const bool alpha = texture == Texture::DXT5 || texture == Texture::YG10;
    const size_t size = alpha ? 16 : 8;

    // Ett rutfält på n x n bildpunkter, med kanten upprepad utanför bilden och alfan inräknad i färgen.
    auto fetch = [&](uint32_t x0, uint32_t y0, uint32_t n, uint8_t* px) {
        for (uint32_t y = 0; y < n; ++y) {
            const uint8_t* row = rgba + size_t(std::min(y0 + y, height - 1)) * stride;
            for (uint32_t x = 0; x < n; ++x, px += 4) {
                std::memcpy(px, row + size_t(std::min(x0 + x, width - 1)) * 4, 4);
                if (alpha) for (int c = 0; c < 3; ++c) px[c] = uint8_t((px[c] * px[3] + 127) / 255);
            }
        }
    };

    Bytes tex(size_t(bw) * bh * size), chroma;
    if (!hq) {
        parallel(bh, [&](uint32_t y0, uint32_t y1) {
            uint8_t px[64];
            for (uint32_t y = y0; y < y1; ++y) for (uint32_t x = 0; x < bw; ++x) {
                fetch(x * 4, y * 4, 4, px);
                uint8_t* dst = &tex[(size_t(y) * bw + x) * size];
                if (alpha) rgbcx::encode_bc3(10, dst, px);
                else rgbcx::encode_bc1(10, dst, px, false, false);
            }
        });
    } else {
        chroma.resize(size_t(bw / 2) * (bh / 2) * 16);
        parallel(bh / 2, [&](uint32_t y0, uint32_t y1) {
            uint8_t px[256], luma[64], cc[32];
            for (uint32_t y = y0; y < y1; ++y) for (uint32_t x = 0; x < bw / 2; ++x) {
                fetch(x * 8, y * 8, 8, px);
                for (uint32_t k = 0; k < 4; ++k) {
                    for (uint32_t i = 0; i < 16; ++i) {
                        const uint8_t* p = px + (((k >> 1) * 4 + i / 4) * 8 + (k & 1) * 4 + i % 4) * 4;
                        luma[i * 4] = uint8_t((p[0] + 2 * p[1] + p[2] + 2) >> 2);
                        luma[i * 4 + 1] = p[3];
                    }
                    uint8_t* dst = &tex[((size_t(y) * 2 + (k >> 1)) * bw + x * 2 + (k & 1)) * size];
                    if (alpha) rgbcx::encode_bc5(dst, luma, 0, 1, 4);
                    else rgbcx::encode_bc4(dst, luma, 4);
                }
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint8_t* p = px + ((i / 4) * 16 + (i % 4) * 2) * 4;
                    int r = 0, g = 0, b = 0;
                    for (const uint8_t* q : {p, p + 4, p + 32, p + 36}) { r += q[0]; g += q[1]; b += q[2]; }
                    cc[i * 2] = clamp8((r - b + 1024 + 4) >> 3);         // Co
                    cc[i * 2 + 1] = clamp8((2 * g - r - b + 2048 + 8) >> 4); // Cg
                }
                rgbcx::encode_bc5(&chroma[(size_t(y) * (bw / 2) + x) * 16], cc, 0, 1, 2);
            }
        });
    }

    static const uint32_t tags[] = {0x44585431, 0x44585435, 0x59434736, 0x59473130}; // DXT1, DXT5, YCG6, YG10
    packet.clear();
    packet.reserve(tex.size() / 2);
    put32(packet, tags[int(texture)]);
    put8(packet, 4); // version 4.0
    put8(packet, 0);
    put8(packet, 0); // packad textur
    put8(packet, 0);
    put32(packet, 0);
    if (!hq) {
        pack_dxt(tex, alpha, packet);
    } else {
        // FFmpegs avkodare räknar höjden i jämna fyra och tar inte emot fler koder än så.
        // Räcker det inte får utfyllnaden under bilden upprepa sista blocket, som bara kostar en kod.
        const size_t used = size_t(bw) * ((height + 3) / 4);
        if (pack_bc4(tex, alpha, packet) > used) {
            for (size_t i = used; i < tex.size() / size; ++i) std::memcpy(&tex[i * size], &tex[(used - 1) * size], size);
            packet.resize(12);
            pack_bc4(tex, alpha, packet);
        }
        pack_bc4(chroma, true, packet);
    }
    set32(packet, 8, packet.size() - 12);
    return true;
}
} // namespace wlcdxv
