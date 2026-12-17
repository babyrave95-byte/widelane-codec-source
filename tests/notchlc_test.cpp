// NotchLC: skadad indata ska aldrig krascha, och bildplanen kan skrivas ut för jämförelse mot originalet.
//   notchlc-test <fil.mov>                 skadetest och hastighet
//   notchlc-test <fil.mov> <bildnr>        skriver planen (12 bitar i uint16) till stdout
#include "wlc2_ffmpeg.h"
extern "C" {
#include <libavformat/avformat.h>
}
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc, char** argv) {
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc < 2) return 2;
    av_log_set_level(AV_LOG_ERROR);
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
