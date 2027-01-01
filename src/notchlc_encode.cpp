#include "notchlc.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <lz4.h>
#include <thread>

namespace notchlc {
namespace {
constexpr int LUMA_TOLERANCE = 6;       // största fel (av 4095) när en rad får färre bitar än fyra
constexpr double CHROMA_TOLERANCE = 64; // största medelkvadratfel (av 4095²) innan en färgruta delas

void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void add32(std::vector<uint8_t>& v, uint32_t x) { v.resize(v.size() + 4); put32(&v[v.size() - 4], x); }
int widen(int v) { return v << 4 | v >> 4; }
int narrow(double v) { return std::clamp(int(std::lround(v * 255.0 / 4095.0)), 0, 255); }

struct Bits { // minst betydande biten först, i hela 32-bitarsord
    std::vector<uint8_t>& out;
    uint64_t hold = 0;
    int used = 0;
    void put(uint32_t v, int n) {
        hold |= uint64_t(v) << used;
        if ((used += n) >= 32) { add32(out, uint32_t(hold)); hold >>= 32; used -= 32; }
    }
    void flush() { if (used) add32(out, uint32_t(hold)); hold = 0; used = 0; }
};

// ---- Ljusstyrka: 4x4 punkter mellan två 12-bitars värden, 1-4 bitar per punkt och rad
uint32_t luma_block(const uint16_t (&v)[4][4], Bits& bits) {
    int low = 4095, high = 0;
    for (auto& r : v) for (int x : r) { low = std::min(low, x); high = std::max(high, x); }
    const int range = high - low;
    uint32_t item = uint32_t(low) | uint32_t(high) << 12;
    if (!range) { for (int r = 0; r < 4; ++r) bits.put(0, 4); return item; }
    for (int r = 0; r < 4; ++r) {
        uint32_t packed[5]{};
        int worst[5]{};
        for (int n = 1; n <= 4; ++n) {
            const int top = (1 << n) - 1;
            for (int k = 0; k < 4; ++k) {
                const int d = v[r][k] - low;
                int q = (d * top + range / 2) / range, best = 1 << 20, at = 0;
                for (int c = std::max(0, q - 1); c <= std::min(top, q + 1); ++c) {
                    const int e = std::abs((range * c + top - 1) / top - d);
                    if (e < best) { best = e; at = c; }
                }
                worst[n] = std::max(worst[n], best);
                packed[n] |= uint32_t(at) << (n * k);
            }
        }
        int n = 1;
        while (n < 4 && worst[n] > std::max(LUMA_TOLERANCE, worst[4])) ++n;
        item |= uint32_t(n - 1) << (24 + 2 * r);
        bits.put(packed[n], 4 * n);
    }
    return item;
}

// ---- Färg: 16 prover mellan två par med 8-bitars värden
struct Pair { double b, r; };
struct Fit { uint8_t bytes[8]; double error; }; // summa av kvadratfel över proverna

Fit fit(const Pair (&s)[16]) {
    Pair mean{0, 0};
    for (auto& p : s) { mean.b += p.b / 16; mean.r += p.r / 16; }
    double bb = 0, rr = 0, br = 0;
    for (auto& p : s) { const double b = p.b - mean.b, r = p.r - mean.r; bb += b * b; rr += r * r; br += b * r; }
    Fit best{};
    best.error = 1e30;
    auto attempt = [&](int b0, int r0, int b1, int r1, uint32_t& index) {
        int cb[4], cr[4];
        for (int i = 0; i < 4; ++i) {
            cb[i] = (widen(b0) * (3 - i) + widen(b1) * i + 2) / 3;
            cr[i] = (widen(r0) * (3 - i) + widen(r1) * i + 2) / 3;
        }
        double sum = 0;
        index = 0;
        for (int i = 0; i < 16; ++i) {
            double least = 1e30;
            uint32_t at = 0;
            for (uint32_t c = 0; c < 4; ++c) {
                const double b = s[i].b - cb[c], r = s[i].r - cr[c], e = b * b + r * r;
                if (e < least) { least = e; at = c; }
            }
            sum += least;
            index |= at << (2 * i);
        }
        if (sum < best.error) {
            best.error = sum;
            const uint8_t b[4] = {uint8_t(b0), uint8_t(r0), uint8_t(b1), uint8_t(r1)};
            std::memcpy(best.bytes, b, 4);
            put32(best.bytes + 4, index);
        }
    };
    uint32_t index = 0;
    // Nästan enfärgat: två grannvärden ger steg om en tredjedel, alltså finare än 8 bitar.
    if (bb + rr < 16 * 300) {
        auto near = [](double v, int& a, int& b) { // värdet ska träffas av nivå 1
            double least = 1e30;
            const int base = std::clamp(int(v * 255 / 4095), 0, 255);
            for (int x = std::max(0, base - 1); x <= std::min(255, base + 1); ++x)
                for (int y = std::max(0, x - 1); y <= std::min(255, x + 1); ++y) {
                    const double e = std::abs(v - (widen(x) * 2 + widen(y) + 2) / 3);
                    if (e < least) { least = e; a = x; b = y; }
                }
        };
        int b0 = 0, b1 = 0, r0 = 0, r1 = 0;
        near(mean.b, b0, b1);
        near(mean.r, r0, r1);
        attempt(b0, r0, b1, r1, index);
        if (best.error < 16 * 9) return best;
    }
    // Riktningen med störst spridning, sedan minsta kvadrat på de valda nivåerna.
    const double angle = 0.5 * std::atan2(2 * br, bb - rr), ux = std::cos(angle), uy = std::sin(angle);
    double lo = 1e30, hi = -1e30;
    for (auto& p : s) { const double t = (p.b - mean.b) * ux + (p.r - mean.r) * uy; lo = std::min(lo, t); hi = std::max(hi, t); }
    Pair a{mean.b + lo * ux, mean.r + lo * uy}, z{mean.b + hi * ux, mean.r + hi * uy};
    for (int round = 0; round < 3; ++round) {
        attempt(narrow(a.b), narrow(a.r), narrow(z.b), narrow(z.r), index);
        double aa = 0, zz = 0, az = 0;
        Pair pa{0, 0}, pz{0, 0};
        for (int i = 0; i < 16; ++i) {
            const double w = (index >> (2 * i) & 3) / 3.0, u = 1 - w;
            aa += u * u; zz += w * w; az += u * w;
            pa.b += u * s[i].b; pa.r += u * s[i].r; pz.b += w * s[i].b; pz.r += w * s[i].r;
        }
        const double det = aa * zz - az * az;
        if (det < 1e-6) break;
        a = {(pa.b * zz - pz.b * az) / det, (pa.r * zz - pz.r * az) / det};
        z = {(pz.b * aa - pa.b * az) / det, (pz.r * aa - pa.r * az) / det};
    }
    return best;
}

// Rutan är 16x16. Ett block täcker 4 * side punkter åt varje håll. Felet räknas mot alla punkter.
struct Tile { uint16_t b[256], r[256]; };
Fit fit_area(const Tile& t, int x, int y, int side) {
    Pair s[16];
    double inside = 0; // spridningen inom varje prov går förlorad vid hopslagning
    for (int i = 0; i < 16; ++i) {
        const int px = x + i % 4 * side, py = y + i / 4 * side;
        double b = 0, r = 0, sq = 0;
        for (int v = 0; v < side; ++v) for (int u = 0; u < side; ++u) {
            const double tb = t.b[(py + v) * 16 + px + u], tr = t.r[(py + v) * 16 + px + u];
            b += tb; r += tr; sq += tb * tb + tr * tr;
        }
        const double n = side * side;
        s[i] = {b / n, r / n};
        inside += sq - (b * b + r * r) / n;
    }
    Fit f = fit(s);
    f.error = f.error * side * side + inside;
    return f;
}

void chroma_tile(const Tile& t, std::vector<uint8_t>& out) {
    auto add = [&](const Fit& f) { out.insert(out.end(), f.bytes, f.bytes + 8); };
    const size_t head = out.size();
    add32(out, 0);
    const Fit all = fit_area(t, 0, 0, 4);
    if (all.error <= CHROMA_TOLERANCE * 256) { add(all); return; }
    uint32_t whole = 0, split = 0;
    for (int q = 0; q < 4; ++q) {
        const int x = q % 2 * 8, y = q / 2 * 8;
        const Fit part = fit_area(t, x, y, 2);
        if (part.error <= CHROMA_TOLERANCE * 64) { whole |= 1u << q; add(part); continue; }
        split |= 15u << (4 * q);
        for (int i = 0; i < 4; ++i) add(fit_area(t, x + i % 2 * 4, y + i / 2 * 4, 1));
    }
    put32(&out[head], whole | split << 16);
}

// ---- Alfa: varje 4x4 är genomskinligt (0), täckande (1) eller åtta steg mellan två 8-bitars värden (2)
uint32_t alpha_tile(const uint16_t (&a)[256], std::vector<uint8_t>& out) {
    uint32_t kinds = 0;
    for (int i = 0; i < 16; ++i) {
        int v[16], low = 4095, high = 0;
        for (int k = 0; k < 16; ++k) {
            v[k] = a[(i / 4 * 4 + k / 4) * 16 + i % 4 * 4 + k % 4];
            low = std::min(low, v[k]); high = std::max(high, v[k]);
        }
        if (high == 0) continue;
        if (low == 4095) { kinds |= 1u << (2 * i); continue; }
        kinds |= 2u << (2 * i);
        int a0 = low * 255 / 4095, a1 = std::min(255, (high * 255 + 4094) / 4095);
        uint64_t item = uint64_t(a0) | uint64_t(a1) << 8;
        for (int k = 0; k < 16; ++k) {
            int best = 1 << 20;
            uint64_t at = 0;
            for (int s = 0; s < 8; ++s) {
                const int e = std::abs((widen(a0) * (7 - s) + widen(a1) * s + 6) / 7 - v[k]);
                if (e < best) { best = e; at = uint64_t(s); }
            }
            item |= at << (16 + 3 * k);
        }
        add32(out, uint32_t(item));
        add32(out, uint32_t(item >> 32));
    }
    return kinds;
}

struct Strip { // 16 rader
    std::vector<uint8_t> luma[4], chroma, alpha;
};
}

bool encode(uint32_t width, uint32_t height, const uint8_t* const data[4], const ptrdiff_t stride[4], std::vector<uint8_t>& packet) {
    if (!width || !height || width > 16384 || height > 16384 || !data[0] || !data[1] || !data[2]) return false;
    const uint32_t bx = (width + 3) / 4, by = (height + 3) / 4, tx = (width + 15) / 16, ty = (height + 15) / 16;
    const uint32_t rows = 40, chroma_tiles = rows + by * 4, blocks = chroma_tiles + tx * ty * 4;
    // Tabellen med ljusblock ska rymma hela 16x16-rutor, annars läser disguise färgerna från fel plats.
    // Blocken ligger ändå med den verkliga bredden (bx), och resten av tabellen är nollor.
    const uint32_t alpha_tiles = blocks + tx * ty * 16 * 4, chroma_data = alpha_tiles + tx * ty * 8;
    std::vector<uint8_t> head(chroma_data);
    std::vector<Strip> strips(ty);

    auto work = [&](uint32_t s) {
        Strip& out = strips[s];
        auto line = [&](int plane, uint32_t y) {
            return reinterpret_cast<const uint16_t*>(data[plane] + ptrdiff_t(std::min(y, height - 1)) * stride[plane]);
        };
        for (uint32_t j = 0; j < 4 && s * 4 + j < by; ++j) {
            const uint16_t* in[4];
            for (uint32_t r = 0; r < 4; ++r) in[r] = line(0, (s * 4 + j) * 4 + r);
            Bits bits{out.luma[j]};
            for (uint32_t x = 0; x < bx; ++x) {
                uint16_t v[4][4];
                for (uint32_t r = 0; r < 4; ++r) for (uint32_t k = 0; k < 4; ++k)
                    v[r][k] = std::min<uint16_t>(4095, in[r][std::min(x * 4 + k, width - 1)]);
                put32(&head[blocks + (size_t(s * 4 + j) * bx + x) * 4], luma_block(v, bits));
            }
            bits.flush();
        }
        for (uint32_t t = 0; t < tx; ++t) {
            Tile tile;
            uint16_t a[256];
            for (uint32_t y = 0; y < 16; ++y) {
                const uint16_t *b = line(1, s * 16 + y), *r = line(2, s * 16 + y), *al = data[3] ? line(3, s * 16 + y) : nullptr;
                for (uint32_t x = 0; x < 16; ++x) {
                    const uint32_t at = std::min(t * 16 + x, width - 1);
                    tile.b[y * 16 + x] = std::min<uint16_t>(4095, b[at]);
                    tile.r[y * 16 + x] = std::min<uint16_t>(4095, r[at]);
                    a[y * 16 + x] = al ? std::min<uint16_t>(4095, al[at]) : 4095;
                }
            }
            // Platserna räknas inom remsan här och flyttas när alla remsor är klara.
            const size_t n = size_t(s) * tx + t;
            put32(&head[chroma_tiles + n * 4], uint32_t(out.chroma.size() / 4));
            chroma_tile(tile, out.chroma);
            put32(&head[alpha_tiles + n * 8 + 4], uint32_t(out.alpha.size() / 4));
            put32(&head[alpha_tiles + n * 8], alpha_tile(a, out.alpha));
        }
    };
    std::atomic<uint32_t> next{0};
    auto loop = [&] { for (uint32_t s; (s = next++) < ty;) work(s); };
    std::vector<std::thread> pool;
    for (unsigned i = 1; i < std::min(std::max(1u, std::thread::hardware_concurrency()), ty); ++i) pool.emplace_back(loop);
    loop();
    for (auto& t : pool) t.join();

    auto get32 = [&](size_t at) { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(head[at + i]) << (8 * i); return v; };
    uint32_t chroma = 0, alpha = 0, luma = 0;
    for (uint32_t s = 0; s < ty; ++s) {
        for (uint32_t n = s * tx; n < (s + 1) * tx; ++n) {
            put32(&head[chroma_tiles + n * 4], get32(chroma_tiles + n * 4) + chroma / 4);
            // En enfärgad alfaruta har ingen data, och Notchs egna filer har då plats 0.
            const uint32_t kinds = get32(alpha_tiles + n * 8);
            const bool empty = kinds == 0 || kinds == 0x55555555u;
            put32(&head[alpha_tiles + n * 8 + 4], empty ? 0 : get32(alpha_tiles + n * 8 + 4) + alpha / 4);
        }
        for (uint32_t j = 0; j < 4 && s * 4 + j < by; ++j) {
            put32(&head[rows + (s * 4 + j) * 4], luma);
            luma += uint32_t(strips[s].luma[j].size());
        }
        chroma += uint32_t(strips[s].chroma.size());
        alpha += uint32_t(strips[s].alpha.size());
    }
    const uint32_t end = chroma_data + chroma + alpha + luma;
    const uint32_t header[10] = {width, height, chroma_tiles / 4, blocks / 4, alpha_tiles / 4, chroma_data / 4, luma, chroma / 4, alpha / 4, end};
    for (int i = 0; i < 10; ++i) put32(&head[size_t(i) * 4], header[i]);
    head.reserve(end);
    auto append = [&](const std::vector<uint8_t>& v) { head.insert(head.end(), v.begin(), v.end()); };
    for (auto& s : strips) append(s.chroma);
    for (auto& s : strips) append(s.alpha);
    for (auto& s : strips) for (auto& l : s.luma) append(l);

    packet.resize(16 + size_t(LZ4_compressBound(int(end))));
    const int packed = LZ4_compress_default(reinterpret_cast<const char*>(head.data()), reinterpret_cast<char*>(&packet[16]), int(end), int(packet.size() - 16));
    if (packed <= 0) return false;
    packet.resize(16 + size_t(packed));
    put32(&packet[0], 0x4E4C4331); // "NLC1"
    put32(&packet[4], end);
    put32(&packet[8], uint32_t(packed));
    put32(&packet[12], 1); // LZ4
    return true;
}
}
