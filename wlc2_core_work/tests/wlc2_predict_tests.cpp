#include "wlc2_predict.h"
#include "wlc2_stream.h"
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
using namespace wlc2fmt;
static void check(bool b, const std::string& why) { if (!b) { std::cerr << "FAIL: " << why << "\n"; std::exit(1); } }
#ifndef WLC2_ENABLE_LZ4
int main() { std::cout << "SKIP: built without LZ4\n"; }
#else
static Stream make(Pixel px, uint32_t w, uint32_t h) {
    Stream s; s.id = 1; s.width = w; s.height = h; s.pixel = px;
    auto add = [&](uint32_t dx, uint32_t dy, uint32_t bytes) { uint32_t pw = (w + dx) >> dx, ph = (h + dy) >> dy; s.planes.push_back({pw, ph, pw * bytes}); };
    switch (px) {
        case Pixel::YUV420P8:  add(0,0,1); add(1,1,1); add(1,1,1); break;
        case Pixel::YUV422P8:  add(0,0,1); add(1,0,1); add(1,0,1); break;
        case Pixel::YUV444P8:  for (int i = 0; i < 3; ++i) add(0,0,1); break;
        case Pixel::YUV420P10: add(0,0,2); add(1,1,2); add(1,1,2); break;
        case Pixel::YUV422P10: case Pixel::YUV422P12: add(0,0,2); add(1,0,2); add(1,0,2); break;
        case Pixel::YUVA444P10: case Pixel::YUVA444P12: case Pixel::GBRAP12: for (int i = 0; i < 4; ++i) add(0,0,2); break;
        case Pixel::RGB8:  add(0,0,3); break;
        case Pixel::RGBA8: add(0,0,4); break;
        default: for (int i = 0; i < 3; ++i) add(0,0,2);
    }
    return s;
}
int main() {
    std::mt19937 rng(7);
    const std::string path = "wlc2_predict_test.wlc";
    size_t cases = 0;
    for (uint16_t px = 1; px <= PIXEL_MAX; ++px)
        for (auto wh : {std::pair<uint32_t,uint32_t>{1,1}, {3,5}, {63,9}, {65,2}, {853,481}, {1920,200}})
            for (int kind = 0; kind < 5; ++kind) { // nollor, max, full slump, mjuk gradient, gradient + brus
                Stream s = make(Pixel(px), wh.first, wh.second);
                size_t n = 0; for (auto& p : s.planes) n += size_t(p.row_bytes) * p.height;
                std::vector<uint8_t> raw(n), enc, dec;
                for (size_t i = 0; i < n; ++i)
                    raw[i] = kind == 0 ? 0 : kind == 1 ? 255 : kind == 2 ? uint8_t(rng()) : kind == 3 ? uint8_t(i / 7) : uint8_t((i & 1) ? i / 4096 % 4 : i / 5 + rng() % 5);
                check(predict_encode(s, raw, enc), "encode");
                check(enc.size() <= n + 4 + 9 * (n / 1000 + 8), "expansion bound");
                check(predict_decode(s, enc.data(), enc.size(), dec, n) && dec == raw, "exact roundtrip, pixel " + std::to_string(px));
                // Skadad data får ge fel eller fel pixlar, men aldrig krascha.
                for (int k = 0; k < 6 && n < 100000; ++k) {
                    auto bad = enc;
                    if (k & 1) bad.resize(rng() % bad.size()); else for (int j = 0; j < 4; ++j) bad[rng() % bad.size()] = uint8_t(rng());
                    predict_decode(s, bad.data(), bad.size(), dec, n);
                }
                ++cases;
                if (kind == 4) { // genom hela filformatet
                    std::string e; StreamWriter w; Packet p; p.stream_id = 1; p.bytes = raw; p.use_lz4 = p.predict = true;
                    check(w.open(path, {s}, e) && w.append(p, e) && w.close(e), e);
                    StreamReader r; Packet q; check(r.open(path, e) && r.packet(0, q, e) && q.bytes == raw, "stream " + e);
                    File f; check(read(path, f, e) && f.packets[0].bytes == raw, "file " + e);
                }
            }
    std::remove(path.c_str());
    std::cout << "PASS: " << cases << " lossless roundtrips, all pixel formats, corrupt input handled\n";
}
#endif
