// NotchLC: skadad indata ska aldrig krascha, och bildplanen kan skrivas ut för jämförelse mot originalet.
//   notchlc-test <fil.mov>                 skadetest och hastighet
//   notchlc-test <fil.mov> <bildnr>        skriver planen (12 bitar i uint16) till stdout
//   notchlc-test sizes                     kodar bilder i olika mått, kontrollerar tabellerna och läser dem med vår och FFmpegs avkodare
#include "wlc2_ffmpeg.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

namespace {
bool check_size(uint32_t w, uint32_t h, bool with_alpha) {
    auto fail = [&](const char* what) { std::printf("FAIL: %ux%u %s: %s\n", w, h, with_alpha ? "alpha" : "opaque", what); return false; };
    const size_t n = size_t(w) * h;
    std::vector<uint16_t> in(n * 4), got(n * 4);
    for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) { // varje plats får ett eget värde, så att förskjutna block syns
        const size_t at = size_t(y) * w + x;
        in[at] = uint16_t((x / 4 * 977 + y / 4 * 1511) % 4096);
        in[n + at] = uint16_t((x / 16 * 701 + y / 16 * 1201) % 4096);
        in[2 * n + at] = uint16_t((x / 16 * 1301 + y / 16 * 503) % 4096);
        in[3 * n + at] = (x / 4 + y / 4) % 3 ? 4095 : 0;
    }
    auto planes = [&](std::vector<uint16_t>& v, uint8_t* (&data)[4], ptrdiff_t (&stride)[4]) {
        for (int p = 0; p < 4; ++p) { data[p] = reinterpret_cast<uint8_t*>(v.data() + n * p); stride[p] = ptrdiff_t(w) * 2; }
    };
    uint8_t *src[4], *dst[4];
    ptrdiff_t stride[4];
    planes(in, src, stride);
    planes(got, dst, stride);
    if (!with_alpha) src[3] = nullptr;
    std::vector<uint8_t> packet, buffer;
    notchlc::Picture p;
    if (!notchlc::encode(w, h, src, stride, packet) || !notchlc::unpack(packet.data(), packet.size(), p, buffer)) return fail("encode or unpack");
    if (p.width != w || p.height != h) return fail("the header must keep the real size");
    const uint32_t bx = (w + 3) / 4, by = (h + 3) / 4, whole = ((w + 15) / 16) * ((h + 15) / 16) * 16;
    if (p.alpha_tiles - p.luma_blocks != whole * 4) return fail("the luma block table is not whole 16x16 tiles");
    for (uint32_t i = bx * by * 4; i < whole * 4; ++i) if (buffer[p.luma_blocks + i]) return fail("the padding is not zero");
    auto same = [&](int plane, const uint8_t* data, ptrdiff_t row, int limit) {
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
            uint16_t v;
            std::memcpy(&v, data + ptrdiff_t(y) * row + x * 2, 2);
            if (std::abs(int(v) - in[n * size_t(plane) + size_t(y) * w + x]) > limit) return false;
        }
        return true;
    };
    if (!notchlc::decode(p, buffer, dst, stride)) return fail("our decoder");
    if (!same(0, dst[0], stride[0], 0) || !same(1, dst[1], stride[1], 16) || !same(2, dst[2], stride[2], 16)) return fail("wrong picture in our decoder");
    if (with_alpha && (!p.has_alpha || !same(3, dst[3], stride[3], 0))) return fail("wrong alpha in our decoder");

    AVCodecContext* dec = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_NOTCHLC));
    AVPacket* pkt = av_packet_alloc();
    AVFrame* f = av_frame_alloc();
    bool ok = avcodec_open2(dec, nullptr, nullptr) >= 0 && av_new_packet(pkt, int(packet.size())) >= 0;
    if (ok) {
        std::memcpy(pkt->data, packet.data(), packet.size());
        ok = avcodec_send_packet(dec, pkt) >= 0 && avcodec_receive_frame(dec, f) >= 0 && f->width == int(w) && f->height == int(h);
    }
    // FFmpegs avkodare har små fel i färgen, därför en större gräns där.
    ok = ok && same(0, f->data[0], f->linesize[0], 16) && same(1, f->data[1], f->linesize[1], 48) && same(2, f->data[2], f->linesize[2], 48);
    av_frame_free(&f);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    return ok || fail("wrong picture in FFmpeg's decoder");
}

int check_sizes() {
    const uint32_t sizes[][2] = {{1920, 1080}, {3840, 2160}, {1920, 1200}, {1280, 720}, {3840, 1080}, {1912, 1072}, {1920, 1076}, {1920, 1084}, {1366, 768}, {1080, 1920}, {1922, 1082}, {1918, 1078}, {17, 33}, {5, 3}};
    int count = 0;
    bool ok = true;
    for (auto& s : sizes) for (bool alpha : {false, true}) { ok = check_size(s[0], s[1], alpha) && ok; ++count; }
    if (ok) std::printf("PASS: %d NotchLC pictures, whole tiles in the tables, right picture in our decoder and FFmpeg's\n", count);
    return ok ? 0 : 1;
}
}

int main(int argc, char** argv) {
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc < 2) return 2;
    av_log_set_level(AV_LOG_ERROR);
    if (!std::strcmp(argv[1], "sizes")) return check_sizes();
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, argv[1], nullptr, nullptr) < 0) return 1;
    int video = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) if (fmt->streams[i]->codecpar->codec_id == AV_CODEC_ID_NOTCHLC) video = int(i);
    if (video < 0) { std::fprintf(stderr, "no NotchLC track\n"); return 1; }
    const long wanted = argc > 2 ? std::atol(argv[2]) : -1;
    AVPacket* pkt = av_packet_alloc();
    std::vector<uint8_t> buffer;
    std::mt19937 rng(7);
    long frames = 0, alpha = 0, rejected = 0, damaged = 0;
    double ms = 0;
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == video) {
            if (wanted < 0 || frames == wanted) {
                AVFrame* f = av_frame_alloc();
                const auto t = std::chrono::steady_clock::now();
                if (!notchff::decode(*pkt, buffer, *f)) { std::fprintf(stderr, "FAIL: frame %ld\n", frames); return 1; }
                ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
                alpha += f->format == AV_PIX_FMT_YUVA444P12LE;
                if (wanted >= 0) for (int p = 0; p < (alpha ? 4 : 3); ++p) for (int y = 0; y < f->height; ++y)
                    std::fwrite(f->data[p] + ptrdiff_t(y) * f->linesize[p], 2, size_t(f->width), stdout);
                av_frame_free(&f);
            }
            if (wanted < 0 && frames < 150) {
                // Byt ut byte i paketet, i den uppackade bufferten och korta av.
                for (int round = 0; round < 6; ++round) {
                    std::vector<uint8_t> bad(pkt->data, pkt->data + pkt->size);
                    if (round == 0) bad.resize(rng() % bad.size() + 1);
                    else for (int k = 0; k < round * 3; ++k) bad[rng() % (round < 3 ? std::min<size_t>(80, bad.size()) : bad.size())] = uint8_t(rng());
                    notchlc::Picture p;
                    bool ok = notchlc::unpack(bad.data(), bad.size(), p, buffer);
                    if (round == 5 && (ok = notchlc::unpack(pkt->data, size_t(pkt->size), p, buffer)))
                        for (size_t k = 40; k < buffer.size(); k += 1 + rng() % 4000) buffer[k] = uint8_t(rng());
                    if (ok && uint64_t(p.width) * p.height < 40000000) {
                        std::vector<uint16_t> plane(size_t(p.width) * p.height);
                        uint8_t* d = reinterpret_cast<uint8_t*>(plane.data());
                        uint8_t* data[4] = {d, d, d, d};
                        const ptrdiff_t row = ptrdiff_t(p.width) * 2, stride[4] = {row, row, row, row};
                        ok = notchlc::decode(p, buffer, data, stride);
                    }
                    ++damaged;
                    rejected += !ok;
                }
            }
            ++frames;
        }
        av_packet_unref(pkt);
    }
    if (wanted < 0) std::printf("PASS: %ld NotchLC frames (%ld with alpha), %.2f ms per frame, %ld damaged packets handled (%ld rejected)\n", frames, alpha, ms / double(std::max(1L, frames)), damaged, rejected);
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
}
