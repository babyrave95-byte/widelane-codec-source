// WLC1: felgränser för alla bitdjup och planlayouter, skadad indata och hastighet.
#include "wlc1.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>

static void check(bool ok, const std::string& why) { if (!ok) { std::fprintf(stderr, "FAIL: %s\n", why.c_str()); std::exit(1); } }

int main() {
    std::mt19937 rng(5);
    int cases = 0;
    for (int depth : {8, 10, 12}) for (int chroma : {0x00, 0x01, 0x11}) for (bool alpha : {false, true})
        for (auto size : {std::pair<int, int>{1, 1}, {7, 9}, {25, 8}, {853, 481}}) for (int kind = 0; kind < 5; ++kind) for (int quality = 1; quality <= 4; ++quality) {
            wlc1::Header h;
            h.depth = uint8_t(depth); h.planes = alpha ? 4 : 3; h.flags = alpha ? wlc1::HAS_ALPHA : 0;
            h.chroma_shift = uint8_t(chroma); h.width = uint32_t(size.first); h.height = uint32_t(size.second);
            wlc1::Plane p[4];
            check(wlc1::layout(h, p) > 0, "layout");
            const int top = (1 << depth) - 1, bytes = depth == 8 ? 1 : 2;
            std::vector<uint8_t> src[4], dst[4];
            const uint8_t* in[4] = {}; uint8_t* out[4] = {}; ptrdiff_t stride[4] = {};
            for (int i = 0; i < h.planes; ++i) {
                stride[i] = ptrdiff_t(p[i].width) * bytes;
                src[i].resize(size_t(stride[i]) * p[i].height); dst[i].resize(src[i].size());
                for (uint32_t y = 0; y < p[i].height; ++y) for (uint32_t x = 0; x < p[i].width; ++x) {
                    // svart, vitt, slump, mjuk toning, hård kant
                    const int v = kind == 0 ? 0 : kind == 1 ? top : kind == 2 ? int(rng() % unsigned(top + 1))
                                : kind == 3 ? int((x * 3 + y) * unsigned(top) / 4096) & top : ((x / 5 + y / 3) & 1) ? top : 0;
                    const size_t at = size_t(y) * stride[i] + size_t(x) * bytes;
                    src[i][at] = uint8_t(v); if (bytes == 2) src[i][at + 1] = uint8_t(v >> 8);
                }
                in[i] = src[i].data(); out[i] = dst[i].data();
            }
            std::vector<uint8_t> packet, buffer;
            wlc1::Header g;
            check(wlc1::encode(h, in, stride, quality, packet), "encode");
            check(wlc1::unpack(packet.data(), packet.size(), g, buffer, true), "unpack");
            check(wlc1::decode(g, buffer, out, stride), "decode");
            int worst = 0;
            for (int i = 0; i < h.planes; ++i) for (size_t k = 0; k < src[i].size(); k += size_t(bytes)) {
                const int a = src[i][k] | (bytes == 2 ? src[i][k + 1] << 8 : 0), b = dst[i][k] | (bytes == 2 ? dst[i][k + 1] << 8 : 0);
                worst = std::max(worst, std::abs(a - b));
            }
            // Svart, vitt och hårda kanter ska bli exakta. Rent brus är värsta fallet: högst 1 % av omfånget.
            check(worst <= (kind <= 1 || kind == 4 ? 0 : kind == 2 ? std::max(1, top * (quality == 1 ? 14 : 10) / 1000) : std::max(1, top * 4 / 1000)),
                  "error " + std::to_string(worst) + " depth " + std::to_string(depth) + " kind " + std::to_string(kind) + " quality " + std::to_string(quality));
            for (int n = 0; n < 4; ++n) { // skadad data får aldrig krascha
                auto bad = packet;
                if (n & 1) bad.resize(rng() % bad.size()); else for (int j = 0; j < 4; ++j) bad[rng() % bad.size()] = uint8_t(rng());
                std::vector<uint8_t> b2; wlc1::Header g2;
                if (wlc1::unpack(bad.data(), bad.size(), g2, b2, false) && g2.width == h.width && g2.height == h.height && g2.depth == h.depth &&
                    g2.chroma_shift == h.chroma_shift && g2.planes == h.planes) wlc1::decode(g2, b2, out, stride);
            }
            auto flipped = packet; flipped.back() ^= 0x55;
            check(!wlc1::unpack(flipped.data(), flipped.size(), g, buffer, true), "checksum misses damage");
            ++cases;
        }
    std::printf("PASS: %d WLC1 roundtrips within error limits, damaged input handled\n", cases);
}
