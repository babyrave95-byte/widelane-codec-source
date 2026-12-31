#pragma once
// Gemensam översättning mellan WLC2-formatet och FFmpeg. Används av både transcoder och spelare.
#include "wlc2_stream.h"
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#include <libavutil/channel_layout.h>
}

namespace wlc2ff {
struct PixelMap { wlc2fmt::Pixel wlc; AVPixelFormat av; };
inline constexpr PixelMap PIXELS[] = {
    {wlc2fmt::Pixel::YUV420P8,   AV_PIX_FMT_YUV420P},
    {wlc2fmt::Pixel::YUV422P8,   AV_PIX_FMT_YUV422P},
    {wlc2fmt::Pixel::YUV444P8,   AV_PIX_FMT_YUV444P},
    {wlc2fmt::Pixel::YUV420P10,  AV_PIX_FMT_YUV420P10LE},
    {wlc2fmt::Pixel::YUV422P10,  AV_PIX_FMT_YUV422P10LE},
    {wlc2fmt::Pixel::YUV444P10,  AV_PIX_FMT_YUV444P10LE},
    {wlc2fmt::Pixel::YUVA444P10, AV_PIX_FMT_YUVA444P10LE},
    {wlc2fmt::Pixel::YUV422P12,  AV_PIX_FMT_YUV422P12LE},
    {wlc2fmt::Pixel::YUV444P12,  AV_PIX_FMT_YUV444P12LE},
    {wlc2fmt::Pixel::YUVA444P12, AV_PIX_FMT_YUVA444P12LE},
    {wlc2fmt::Pixel::GBRP10,     AV_PIX_FMT_GBRP10LE},
    {wlc2fmt::Pixel::GBRP12,     AV_PIX_FMT_GBRP12LE},
    {wlc2fmt::Pixel::GBRAP12,    AV_PIX_FMT_GBRAP12LE},
    {wlc2fmt::Pixel::RGB8,       AV_PIX_FMT_RGB24},
    {wlc2fmt::Pixel::RGBA8,      AV_PIX_FMT_RGBA},
};
inline AVPixelFormat to_av(wlc2fmt::Pixel p) {
    for (const auto& m : PIXELS) if (m.wlc == p) return m.av;
    return AV_PIX_FMT_NONE;
}
inline bool from_av(AVPixelFormat f, wlc2fmt::Pixel& out) {
    for (const auto& m : PIXELS) if (m.av == f) { out = m.wlc; return true; }
    return false;
}
inline int bit_depth(wlc2fmt::Pixel p) {
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(to_av(p));
    return d ? d->comp[0].depth : 8;
}
inline bool has_alpha(wlc2fmt::Pixel p) {
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(to_av(p));
    return d && (d->flags & AV_PIX_FMT_FLAG_ALPHA);
}
inline AVCodecID to_codec(wlc2fmt::Sample s) {
    switch (s) {
        case wlc2fmt::Sample::PCM_S16LE: return AV_CODEC_ID_PCM_S16LE;
        case wlc2fmt::Sample::PCM_S24LE: return AV_CODEC_ID_PCM_S24LE;
        case wlc2fmt::Sample::PCM_S32LE: return AV_CODEC_ID_PCM_S32LE;
        case wlc2fmt::Sample::PCM_F32LE: return AV_CODEC_ID_PCM_F32LE;
    }
    return AV_CODEC_ID_NONE;
}
inline bool from_codec(AVCodecID id, wlc2fmt::Sample& s) {
    for (int i = 1; i <= wlc2fmt::SAMPLE_MAX; ++i)
        if (to_codec(wlc2fmt::Sample(i)) == id) { s = wlc2fmt::Sample(i); return true; }
    return false;
}
// Spår utan angiven kanalordning (vanligt för mono i QuickTime) får standardlayouten.
inline void fix_layout(AVChannelLayout& l) {
    const int n = l.nb_channels;
    if (l.order == AV_CHANNEL_ORDER_UNSPEC && n > 0 && n <= 8) {
        av_channel_layout_uninit(&l);
        av_channel_layout_default(&l, n);
    }
}
inline AVCodecContext* open_pcm_decoder(const wlc2fmt::Stream& s) {
    const AVCodec* codec = avcodec_find_decoder(to_codec(s.sample));
    AVCodecContext* c = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!c) return nullptr;
    c->sample_rate = static_cast<int>(s.sample_rate);
    if (!s.channel_mask || av_channel_layout_from_mask(&c->ch_layout, s.channel_mask) < 0 ||
        c->ch_layout.nb_channels != s.channels) {
        av_channel_layout_uninit(&c->ch_layout);
        av_channel_layout_default(&c->ch_layout, s.channels);
    }
    c->pkt_timebase = AVRational{static_cast<int>(s.time_num), static_cast<int>(s.time_den)};
    if (avcodec_open2(c, codec, nullptr) < 0) avcodec_free_context(&c);
    return c;
}
// Matris att räkna med när filen inte anger någon: HD och uppåt är BT.709, SD är BT.601.
inline AVColorSpace effective_matrix(AVColorSpace cs, int height) {
    if (cs == AVCOL_SPC_UNSPECIFIED || cs == AVCOL_SPC_RGB || cs == AVCOL_SPC_RESERVED)
        return height > 576 ? AVCOL_SPC_BT709 : AVCOL_SPC_SMPTE170M;
    return cs == AVCOL_SPC_BT2020_CL ? AVCOL_SPC_BT2020_NCL : cs;
}
}

// Samma översättning för WLC1. Alla format är planära med 8, 10 eller 12 bitar.
#include "wlc1.h"
namespace wlc1ff {
inline constexpr AVPixelFormat PIXELS[] = {
    AV_PIX_FMT_YUV420P,     AV_PIX_FMT_YUV422P,     AV_PIX_FMT_YUV444P,     AV_PIX_FMT_YUVA444P,
    AV_PIX_FMT_YUV420P10LE, AV_PIX_FMT_YUV422P10LE, AV_PIX_FMT_YUV444P10LE, AV_PIX_FMT_YUVA444P10LE,
    AV_PIX_FMT_YUV420P12LE, AV_PIX_FMT_YUV422P12LE, AV_PIX_FMT_YUV444P12LE, AV_PIX_FMT_YUVA444P12LE,
    AV_PIX_FMT_GBRP,        AV_PIX_FMT_GBRP10LE,    AV_PIX_FMT_GBRP12LE,
    AV_PIX_FMT_GBRAP,       AV_PIX_FMT_GBRAP10LE,   AV_PIX_FMT_GBRAP12LE};
inline wlc1::Header header_for(AVPixelFormat f, int width, int height) {
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(f);
    wlc1::Header h;
    h.depth = uint8_t(d->comp[0].depth);
    h.planes = d->nb_components;
    h.chroma_shift = uint8_t(d->log2_chroma_w | d->log2_chroma_h << 4);
    h.flags = (d->flags & AV_PIX_FMT_FLAG_ALPHA ? wlc1::HAS_ALPHA : 0) | (d->flags & AV_PIX_FMT_FLAG_RGB ? wlc1::IS_RGB : 0);
    h.width = uint32_t(width);
    h.height = uint32_t(height);
    return h;
}
inline AVPixelFormat to_av(const wlc1::Header& h) {
    for (const AVPixelFormat f : PIXELS) {
        const wlc1::Header c = header_for(f, 1, 1);
        if (c.depth == h.depth && c.planes == h.planes && c.chroma_shift == h.chroma_shift && c.flags == h.flags) return f;
    }
    return AV_PIX_FMT_NONE;
}
}

// NotchLC till en vanlig FFmpeg-bild, gemensamt för spelaren och transcodern.
#include "notchlc.h"
namespace notchff {
// false = skadat paket. Alfaplanet finns bara när bilden har alfa.
inline bool decode(const AVPacket& pkt, std::vector<uint8_t>& buffer, AVFrame& f) {
    notchlc::Picture p;
    if (pkt.size <= 0 || !notchlc::unpack(pkt.data, size_t(pkt.size), p, buffer)) return false;
    f.format = p.has_alpha ? AV_PIX_FMT_YUVA444P12LE : AV_PIX_FMT_YUV444P12LE;
    f.width = int(p.width);
    f.height = int(p.height);
    if (av_frame_get_buffer(&f, 0) < 0) return false;
    const ptrdiff_t stride[4] = {f.linesize[0], f.linesize[1], f.linesize[2], f.linesize[3]};
    // FFmpeg märker NotchLC som RGB, men bilden är YCbCr med BT.601-matris i alla storlekar.
    // Filen anger ingen gammakurva; värdena är oförändrade från vanligt BT.709-material.
    f.colorspace = AVCOL_SPC_SMPTE170M;
    f.color_range = AVCOL_RANGE_JPEG;
    f.color_primaries = AVCOL_PRI_BT709;
    f.color_trc = AVCOL_TRC_BT709;
    return notchlc::decode(p, buffer, f.data, stride);
}
}

// DXV i hög kvalitet avkodas av FFmpeg till YCoCg med halverad färg, som swscale inte har någon matris för.
// Görs om till vanlig RGB med rak alfa, gemensamt för spelaren och transcodern.
#include <algorithm>
namespace dxvff {
// Andra bilder lämnas orörda. false = slut på minne.
inline bool to_rgb(AVFrame& f) {
    const bool alpha = f.format == AV_PIX_FMT_YUVA420P;
    if (f.colorspace != AVCOL_SPC_YCGCO || (!alpha && f.format != AV_PIX_FMT_YUV420P)) return true;
    AVFrame* o = av_frame_alloc();
    if (!o) return false;
    o->format = alpha ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB24;
    o->width = f.width;
    o->height = f.height;
    if (av_frame_get_buffer(o, 0) < 0 || av_frame_copy_props(o, &f) < 0) { av_frame_free(&o); return false; }
    o->colorspace = AVCOL_SPC_RGB;
    o->color_range = AVCOL_RANGE_UNSPECIFIED;
    // FFmpeg fyller bara hela fyrarader av färgen, så vid till exempel höjden 540 saknas de två sista. Upprepa då den sista hela.
    const int cw = (f.width + 1) / 2, ch = std::max(1, std::min((f.height + 1) / 2, (f.height + 3) / 4 * 4 / 8 * 4)), step = alpha ? 4 : 3;
    for (int y = 0; y < f.height; ++y) {
        const int y0 = std::min(y / 2, ch - 1), y1 = std::clamp(y / 2 + (y & 1 ? 1 : -1), 0, ch - 1);
        const uint8_t* luma = f.data[0] + ptrdiff_t(y) * f.linesize[0];
        const uint8_t* a = alpha ? f.data[3] + ptrdiff_t(y) * f.linesize[3] : nullptr;
        uint8_t* out = o->data[0] + ptrdiff_t(y) * o->linesize[0];
        for (int x = 0; x < f.width; ++x, out += step) {
            const int x0 = x / 2, x1 = std::clamp(x0 + (x & 1 ? 1 : -1), 0, cw - 1);
            int c[2]; // Cg och Co i sextondelar
            for (int i = 0; i < 2; ++i) {
                const uint8_t* p = f.data[1 + i] + ptrdiff_t(y0) * f.linesize[1 + i];
                const uint8_t* q = f.data[1 + i] + ptrdiff_t(y1) * f.linesize[1 + i];
                c[i] = 9 * p[x0] + 3 * p[x1] + 3 * q[x0] + q[x1] - 16 * 128;
            }
            int rgb[3] = {luma[x] * 16 - c[0] + c[1], luma[x] * 16 + c[0], luma[x] * 16 - c[0] - c[1]};
            for (int i = 0; i < 3; ++i) {
                int v = std::clamp((rgb[i] + 8) >> 4, 0, 255);
                if (a) v = a[x] ? std::min(255, (v * 255 + a[x] / 2) / a[x]) : 0; // färgen är premultiplicerad
                out[i] = uint8_t(v);
            }
            if (a) out[3] = a[x];
        }
    }
    av_frame_unref(&f);
    av_frame_move_ref(&f, o);
    av_frame_free(&o);
    return true;
}
}
