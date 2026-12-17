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
