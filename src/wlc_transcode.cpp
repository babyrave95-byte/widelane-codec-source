#include "wlc_transcode.h"
#include "wlc.h"
#include "wlc_hap.h"
#include "wlc_dxv.h"
#include "wlc2_ffmpeg.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace fs = std::filesystem;

const char* codec_suffix_and_ext(TargetCodec codec) {
    switch (codec) {
        case TargetCodec::WLC1:            return "_wlc1.mov";
        case TargetCodec::WLC2:            return "_wlc2.wlc";
        case TargetCodec::ProRes4444:      return "_prores4444.mov";
        case TargetCodec::ProRes422HQ:     return "_prores422hq.mov";
        case TargetCodec::HAP:             return "_hap.mov";
        case TargetCodec::HAPAlpha:        return "_hap_alpha.mov";
        case TargetCodec::H264:            return "_h264.mp4";
        case TargetCodec::NotchLC:         return "_notchlc.mov";
        case TargetCodec::DXV:             return "_dxv.mov";
        case TargetCodec::DXVAlpha:        return "_dxv_alpha.mov";
        case TargetCodec::DXVHQ:           return "_dxv_hq.mov";
        case TargetCodec::DXVHQAlpha:      return "_dxv_hq_alpha.mov";
        case TargetCodec::Count:           break;
    }
    return ".mov";
}

namespace {

bool is_dxv(TargetCodec c) {
    return c == TargetCodec::DXV || c == TargetCodec::DXVAlpha || c == TargetCodec::DXVHQ || c == TargetCodec::DXVHQAlpha;
}
// Format som inte har plats för alfa trots att bilden lämnas som RGBA.
bool drops_alpha(TargetCodec c) { return c == TargetCodec::HAP || c == TargetCodec::DXV || c == TargetCodec::DXVHQ; }

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };

std::string av_text(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, buf, sizeof buf);
    return buf;
}
int check(int ret, const char* what) {
    if (ret < 0) throw Error(std::string(what) + ": " + av_text(ret));
    return ret;
}
template <class T> T* check_ptr(T* p, const char* what) {
    if (!p) throw Error(std::string(what) + " failed");
    return p;
}

struct FrameFree  { void operator()(AVFrame* p) const { av_frame_free(&p); } };
struct PacketFree { void operator()(AVPacket* p) const { av_packet_free(&p); } };
struct CodecFree  { void operator()(AVCodecContext* p) const { avcodec_free_context(&p); } };
struct SwsFree    { void operator()(SwsContext* p) const { sws_free_context(&p); } };
struct SwrFree    { void operator()(SwrContext* p) const { swr_free(&p); } };
struct FifoFree   { void operator()(AVAudioFifo* p) const { av_audio_fifo_free(p); } };
using FramePtr  = std::unique_ptr<AVFrame, FrameFree>;
using PacketPtr = std::unique_ptr<AVPacket, PacketFree>;
using CodecPtr  = std::unique_ptr<AVCodecContext, CodecFree>;

FramePtr  new_frame()  { return FramePtr(check_ptr(av_frame_alloc(), "Frame allocation")); }
PacketPtr new_packet() { return PacketPtr(check_ptr(av_packet_alloc(), "Packet allocation")); }

const AVPixFmtDescriptor* pix_desc(int f) { return av_pix_fmt_desc_get(static_cast<AVPixelFormat>(f)); }
bool pix_has_alpha(int f) { auto d = pix_desc(f); return d && (d->flags & AV_PIX_FMT_FLAG_ALPHA); }
bool pix_is_rgb(int f)    { auto d = pix_desc(f); return d && (d->flags & AV_PIX_FMT_FLAG_RGB); }

// ---------------------------------------------------------------- Källa

struct AudioInput {
    int key = -1; // strömindex (FFmpeg) eller ström-id (WLC2)
    CodecPtr dec;
    AVRational tb{1, 48000};
    AVCodecID codec = AV_CODEC_ID_NONE;
    const AVStream* stream = nullptr;
};

struct Event { int track = -1; FramePtr frame; }; // track -1 = video

class Source {
public:
    AVRational tb{1, 30};    // tidsbas på utgående videotid
    AVRational fps{30, 1};
    int64_t estimated_frames = 0;
    std::vector<AudioInput> audio;
    wlc2fmt::HDRMetadata hdr;
    AVFormatContext* fmt = nullptr;
    const AVStream* video = nullptr;
    uint64_t damaged = 0;

    ~Source() { avformat_close_input(&fmt); }

    void open(const std::string& path) {
        char magic[8]{};
        { std::ifstream f(path, std::ios::binary); f.read(magic, 8); if (!f) throw Error("Could not open input file"); }
        if (!std::memcmp(magic, "WLC2EXP1", 8))
            throw Error("This is an old experimental WLC2EXP1 file. Re-export it from the original source");
        if (!std::memcmp(magic, "WLC2FMT2", 8)) open_wlc2(path);
        else open_ffmpeg(path);
    }

    // Nästa avkodade bild- eller ljudruta i filordning. false = slut.
    bool next(Event& out) {
        while (ready_.empty()) {
            if (eof_) return false;
            if (is_wlc2_) read_wlc2(); else read_ffmpeg();
        }
        out = std::move(ready_.front());
        ready_.pop_front();
        return true;
    }

private:
    wlc2fmt::StreamReader reader_;
    const wlc2fmt::Stream* wlc2_video_ = nullptr;
    size_t cursor_ = 0;
    bool is_wlc2_ = false, is_wlc1_ = false, is_notchlc_ = false, notch_started_ = false, notch_alpha_ = false, eof_ = false;
    CodecPtr vdec_;
    AVRational in_tb_{1, 30};
    int64_t start_us_ = 0;       // gemensam nollpunkt för ljud och bild
    int64_t last_pts_ = -1;
    std::deque<Event> ready_;
    PacketPtr pkt_ = new_packet();
    FramePtr tmp_ = new_frame();
    std::vector<uint8_t> rgba_;  // uppackad WLC1-bild

    void open_wlc2(const std::string& path) {
        is_wlc2_ = true;
        std::string e;
        if (!reader_.open(path, e)) throw Error("WLC2: " + e);
        for (const auto& s : reader_.streams()) {
            if (s.kind == wlc2fmt::Kind::Video) {
                if (!wlc2_video_) wlc2_video_ = &s;
                continue;
            }
            AudioInput a;
            a.key = static_cast<int>(s.id);
            a.codec = wlc2ff::to_codec(s.sample);
            a.dec.reset(check_ptr(wlc2ff::open_pcm_decoder(s), "WLC2 audio decoder"));
            a.tb = a.dec->pkt_timebase;
            audio.push_back(std::move(a));
        }
        if (!wlc2_video_) throw Error("WLC2: no video stream");
        hdr = wlc2_video_->hdr;
        in_tb_ = tb = AVRational{static_cast<int>(wlc2_video_->time_num), static_cast<int>(wlc2_video_->time_den)};

        // Bildfrekvens ur de verkliga tidsstämplarna.
        std::vector<int64_t> delta;
        int64_t prev = AV_NOPTS_VALUE, first_us = INT64_MAX;
        std::vector<uint32_t> seen;
        for (const auto& ix : reader_.index()) {
            if (std::find(seen.begin(), seen.end(), ix.stream_id) == seen.end()) {
                seen.push_back(ix.stream_id);
                for (const auto& s : reader_.streams()) if (s.id == ix.stream_id)
                    first_us = std::min(first_us, av_rescale_q(ix.pts,
                        AVRational{static_cast<int>(s.time_num), static_cast<int>(s.time_den)}, AV_TIME_BASE_Q));
            }
            if (ix.stream_id != wlc2_video_->id) continue;
            ++estimated_frames;
            if (prev != AV_NOPTS_VALUE && ix.pts > prev) delta.push_back(ix.pts - prev);
            prev = ix.pts;
        }
        if (first_us != INT64_MAX) start_us_ = first_us;
        if (!delta.empty()) {
            std::nth_element(delta.begin(), delta.begin() + delta.size() / 2, delta.end());
            av_reduce(&fps.num, &fps.den, tb.den, int64_t(tb.num) * delta[delta.size() / 2], INT32_MAX);
        }
    }

    void open_ffmpeg(const std::string& path) {
        check(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr), "Could not open input file");
        // WLC1 är okänd för FFmpeg och ger annars missvisande varningar.
        const int level = av_log_get_level();
        av_log_set_level(AV_LOG_QUIET);
        const int info = avformat_find_stream_info(fmt, nullptr);
        av_log_set_level(level);
        check(info, "Could not read stream info");

        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            AVStream* st = fmt->streams[i];
            const AVCodecParameters* par = st->codecpar;
            const bool wlc1 = par->codec_tag == wlc::FOURCC_WLC1;
            if ((wlc1 || par->codec_type == AVMEDIA_TYPE_VIDEO) && !video &&
                !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
                video = st;
                is_wlc1_ = wlc1;
            } else if (par->codec_type == AVMEDIA_TYPE_AUDIO) {
                AudioInput a;
                a.key = static_cast<int>(i);
                a.codec = par->codec_id;
                a.stream = st;
                a.tb = st->time_base;
                a.dec = open_decoder(st, "audio");
                wlc2ff::fix_layout(a.dec->ch_layout);
                audio.push_back(std::move(a));
            } else {
                st->discard = AVDISCARD_ALL;
            }
        }
        if (!video) throw Error("No video stream found");
        is_notchlc_ = !is_wlc1_ && video->codecpar->codec_id == AV_CODEC_ID_NOTCHLC;
        if (!is_wlc1_ && !is_notchlc_) vdec_ = open_decoder(video, "video");
        if (fmt->start_time != AV_NOPTS_VALUE) start_us_ = fmt->start_time;

        in_tb_ = tb = video->time_base;
        const AVRational avg = video->avg_frame_rate, real = video->r_frame_rate;
        if (avg.num > 0 && avg.den > 0) fps = avg;
        else if (real.num > 0 && real.den > 0) fps = real;
        // Konstant bildfrekvens: lägg bilderna på ett exakt rutnät. Annars behålls källans tider.
        if (avg.num > 0 && real.num > 0 && std::abs(av_q2d(avg) / av_q2d(real) - 1.0) < 0.001) {
            fps = real;
            tb = av_inv_q(real);
        }
        estimated_frames = video->nb_frames;
        if (estimated_frames <= 0 && fmt->duration > 0)
            estimated_frames = static_cast<int64_t>(double(fmt->duration) / AV_TIME_BASE * av_q2d(fps));

        const auto* md = side_data(AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
        if (md && md->size >= sizeof(AVMasteringDisplayMetadata)) set_mastering(md->data);
        const auto* cl = side_data(AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
        if (cl && cl->size >= sizeof(AVContentLightMetadata)) set_light(cl->data);
    }

    void set_mastering(const uint8_t* data) {
        const auto* m = reinterpret_cast<const AVMasteringDisplayMetadata*>(data);
        if (!m->has_primaries || !m->has_luminance) return;
        auto u = [](AVRational v, double scale) { return static_cast<uint32_t>(av_q2d(v) * scale + 0.5); };
        hdr.mastering_present = true;
        for (int c = 0; c < 3; ++c) {
            hdr.primaries_x[c] = uint16_t(u(m->display_primaries[c][0], 50000));
            hdr.primaries_y[c] = uint16_t(u(m->display_primaries[c][1], 50000));
        }
        hdr.white_x = uint16_t(u(m->white_point[0], 50000));
        hdr.white_y = uint16_t(u(m->white_point[1], 50000));
        hdr.max_luminance = u(m->max_luminance, 10000);
        hdr.min_luminance = u(m->min_luminance, 10000);
    }
    void set_light(const uint8_t* data) {
        const auto* l = reinterpret_cast<const AVContentLightMetadata*>(data);
        hdr.light_present = true;
        hdr.max_cll = uint16_t(l->MaxCLL);
        hdr.max_fall = uint16_t(l->MaxFALL);
    }

    const AVPacketSideData* side_data(AVPacketSideDataType t) const {
        return av_packet_side_data_get(video->codecpar->coded_side_data, video->codecpar->nb_coded_side_data, t);
    }

    static CodecPtr open_decoder(const AVStream* st, const char* kind) {
        const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!codec) throw Error(std::string("No decoder for the ") + kind + " track (" +
                                avcodec_get_name(st->codecpar->codec_id) + ")");
        CodecPtr c(check_ptr(avcodec_alloc_context3(codec), "Decoder allocation"));
        check(avcodec_parameters_to_context(c.get(), st->codecpar), "Decoder parameters");
        c->pkt_timebase = st->time_base;
        c->thread_count = 0;
        check(avcodec_open2(c.get(), codec, nullptr), "Could not open decoder");
        return c;
    }

    void push_video(FramePtr f, int64_t pts, int64_t duration) {
        if (f->format == AV_PIX_FMT_NONE) throw Error("Unknown pixel format");
        // "yuvj" är gamla namn för full range.
        auto full = [&](AVPixelFormat p) { f->format = p; f->color_range = AVCOL_RANGE_JPEG; };
        if (f->format == AV_PIX_FMT_YUVJ420P) full(AV_PIX_FMT_YUV420P);
        else if (f->format == AV_PIX_FMT_YUVJ422P) full(AV_PIX_FMT_YUV422P);
        else if (f->format == AV_PIX_FMT_YUVJ444P) full(AV_PIX_FMT_YUV444P);

        // HEVC m.fl. bär ofta HDR-metadata i bildströmmen i stället för i containern.
        if (!hdr.mastering_present)
            if (const auto* sd = av_frame_get_side_data(f.get(), AV_FRAME_DATA_MASTERING_DISPLAY_METADATA)) set_mastering(sd->data);
        if (!hdr.light_present)
            if (const auto* sd = av_frame_get_side_data(f.get(), AV_FRAME_DATA_CONTENT_LIGHT_LEVEL)) set_light(sd->data);

        int64_t t = last_pts_ + 1;
        if (pts != AV_NOPTS_VALUE) {
            const int64_t base = av_rescale_q(start_us_, AV_TIME_BASE_Q, in_tb_);
            t = av_rescale_q(pts - base, in_tb_, tb);
        }
        f->pts = last_pts_ = std::max(t, last_pts_ + 1);
        f->duration = std::max<int64_t>(1, av_rescale_q(duration > 0 ? duration : 0, in_tb_, tb));
        if (duration <= 0) f->duration = std::max<int64_t>(1, av_rescale_q(1, av_inv_q(fps), tb));
        f->pict_type = AV_PICTURE_TYPE_NONE; // låt målkodaren välja bildtyp själv
        ready_.push_back({-1, std::move(f)});
    }

    // Returnerar false om paketet var skadat.
    bool decode(AVCodecContext* dec, const AVPacket* p, int track) {
        int r = avcodec_send_packet(dec, p);
        if (r < 0 && r != AVERROR_EOF) return false;
        while ((r = avcodec_receive_frame(dec, tmp_.get())) >= 0) {
            FramePtr f = new_frame();
            av_frame_move_ref(f.get(), tmp_.get());
            if (track < 0) {
                const int64_t pts = f->best_effort_timestamp, dur = f->duration;
                if (!dxvff::to_rgb(*f)) throw Error("Frame buffer failed");
                push_video(std::move(f), pts, dur);
            } else {
                push_audio(track, std::move(f));
            }
        }
        return r == AVERROR(EAGAIN) || r == AVERROR_EOF;
    }

    void push_audio(int track, FramePtr f) {
        // Ljudtid räknas om till källans samplingstakt, från den gemensamma nollpunkten.
        const auto& a = audio[track];
        const AVRational sample_tb{1, a.dec->sample_rate};
        if (f->pts != AV_NOPTS_VALUE)
            f->pts = av_rescale_q(f->pts, a.tb, sample_tb) - av_rescale_q(start_us_, AV_TIME_BASE_Q, sample_tb);
        ready_.push_back({track, std::move(f)});
    }

    void read_ffmpeg() {
        const int r = av_read_frame(fmt, pkt_.get());
        if (r == AVERROR_EOF) {
            eof_ = true;
            if (vdec_) decode(vdec_.get(), nullptr, -1);
            for (size_t i = 0; i < audio.size(); ++i) decode(audio[i].dec.get(), nullptr, int(i));
            return;
        }
        check(r, "Read error in input file");
        if (pkt_->stream_index == video->index) {
            if (is_wlc1_ && wlc1::is_packet(pkt_->data, size_t(pkt_->size))) {
                wlc1::Header h;
                if (!wlc1::unpack(pkt_->data, size_t(pkt_->size), h, rgba_, true)) throw Error("Damaged WLC1 frame");
                FramePtr f = new_frame();
                f->format = wlc1ff::to_av(h);
                if (f->format == AV_PIX_FMT_NONE) throw Error("Unknown WLC1 pixel format");
                f->width = int(h.width);
                f->height = int(h.height);
                check(av_frame_get_buffer(f.get(), 0), "Frame buffer");
                const ptrdiff_t stride[4] = {f->linesize[0], f->linesize[1], f->linesize[2], f->linesize[3]};
                if (!wlc1::decode(h, rgba_, f->data, stride)) throw Error("Damaged WLC1 frame");
                f->color_primaries = AVColorPrimaries(h.primaries);
                f->color_trc = AVColorTransferCharacteristic(h.transfer);
                f->colorspace = AVColorSpace(h.matrix);
                f->color_range = AVColorRange(h.range);
                f->chroma_location = AVChromaLocation(h.chroma_location);
                push_video(std::move(f), pkt_->pts, pkt_->duration);
            } else if (is_wlc1_) {
                wlc::FrameHeader h{};
                if (!wlc::decode_frame_to_rgba(pkt_->data, size_t(pkt_->size), h, rgba_)) throw Error("Damaged WLC1 frame");
                FramePtr f = new_frame();
                f->format = (h.flags & wlc::FLAG_HAS_ALPHA) ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB0;
                f->width = int(h.width);
                f->height = int(h.height);
                check(av_frame_get_buffer(f.get(), 0), "Frame buffer");
                for (int y = 0; y < f->height; ++y)
                    std::memcpy(f->data[0] + ptrdiff_t(y) * f->linesize[0], &rgba_[size_t(y) * f->width * 4], size_t(f->width) * 4);
                copy_tags(*f, *video->codecpar);
                push_video(std::move(f), pkt_->pts, pkt_->duration);
            } else if (is_notchlc_) {
                FramePtr f = new_frame();
                if (!notchff::decode(*pkt_, rgba_, *f)) {
                    ++damaged;
                } else {
                    // Utfilens format bestäms av första bilden. Säg till i stället för att tappa alfa i tysthet.
                    if (!notch_started_) notch_alpha_ = pix_has_alpha(f->format);
                    else if (!notch_alpha_ && pix_has_alpha(f->format)) throw Error("NotchLC: alpha starts after the first frame, which is not supported");
                    notch_started_ = true;
                    push_video(std::move(f), pkt_->pts, pkt_->duration);
                }
            } else if (!decode(vdec_.get(), pkt_.get(), -1)) {
                ++damaged;
            }
        } else {
            for (size_t i = 0; i < audio.size(); ++i)
                if (audio[i].key == pkt_->stream_index && !decode(audio[i].dec.get(), pkt_.get(), int(i))) ++damaged;
        }
        av_packet_unref(pkt_.get());
    }

    static void copy_tags(AVFrame& f, const AVCodecParameters& p) {
        f.color_primaries = p.color_primaries;
        f.color_trc = p.color_trc;
        f.colorspace = p.color_space;
        f.color_range = p.color_range;
        f.chroma_location = p.chroma_location;
    }

    void read_wlc2() {
        if (cursor_ >= reader_.index().size()) { eof_ = true; return; }
        wlc2fmt::Packet p;
        std::string e;
        if (!reader_.packet(cursor_++, p, e)) throw Error("WLC2: " + e);
        if (p.stream_id == wlc2_video_->id) {
            const auto& s = *wlc2_video_;
            FramePtr f = new_frame();
            f->format = wlc2ff::to_av(s.pixel);
            f->width = int(s.width);
            f->height = int(s.height);
            check(av_frame_get_buffer(f.get(), 0), "Frame buffer");
            size_t offset = 0;
            for (size_t i = 0; i < s.planes.size(); ++i) {
                const auto& pl = s.planes[i];
                if (!f->data[i] || int64_t(pl.row_bytes) > f->linesize[i] ||
                    offset + size_t(pl.row_bytes) * pl.height > p.bytes.size()) throw Error("WLC2: invalid plane layout");
                av_image_copy_plane(f->data[i], f->linesize[i], p.bytes.data() + offset, int(pl.row_bytes), int(pl.row_bytes), int(pl.height));
                offset += size_t(pl.row_bytes) * pl.height;
            }
            f->color_primaries = AVColorPrimaries(s.color.primaries);
            f->color_trc = AVColorTransferCharacteristic(s.color.transfer);
            f->colorspace = AVColorSpace(s.color.matrix);
            f->color_range = AVColorRange(s.color.range);
            f->chroma_location = AVChromaLocation(s.color.chroma_location);
            push_video(std::move(f), p.pts, p.duration);
            return;
        }
        for (size_t i = 0; i < audio.size(); ++i) {
            if (audio[i].key != int(p.stream_id) || p.bytes.empty()) continue;
            check(av_new_packet(pkt_.get(), int(p.bytes.size())), "Audio packet");
            std::memcpy(pkt_->data, p.bytes.data(), p.bytes.size());
            pkt_->pts = pkt_->dts = p.pts;
            const bool ok = decode(audio[i].dec.get(), pkt_.get(), int(i));
            av_packet_unref(pkt_.get());
            if (!ok) throw Error("WLC2: damaged audio packet");
        }
    }
};

// ---------------------------------------------------------------- Bildkonvertering

struct PictureFormat {
    int width = 0, height = 0;
    AVPixelFormat pix = AV_PIX_FMT_NONE;
    AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
    AVColorSpace matrix = AVCOL_SPC_UNSPECIFIED;
};

// Konverterar direkt mellan käll- och målformat, med rätt färgmatris. Lika format skickas orörda.
class Converter {
public:
    FramePtr convert(FramePtr in, const PictureFormat& want) {
        in->width = std::min(in->width, want.width == in->width - 1 ? want.width : in->width); // udda mått till H.264: beskär
        in->height = std::min(in->height, want.height == in->height - 1 ? want.height : in->height);
        const bool in_full = in->color_range == AVCOL_RANGE_JPEG;
        const bool out_full = want.range == AVCOL_RANGE_JPEG;
        if (in->format == want.pix && in->width == want.width && in->height == want.height &&
            (pix_is_rgb(want.pix) || in_full == out_full)) return in;

        const AVColorSpace matrix = wlc2ff::effective_matrix(in->colorspace, in->height);
        if (!sws_ || key_.width != in->width || key_.height != in->height || key_.pix != in->format ||
            key_.matrix != matrix || (key_.range == AVCOL_RANGE_JPEG) != in_full) {
            sws_.reset(check_ptr(sws_alloc_context(), "Color converter"));
            SwsContext* c = sws_.get();
            c->src_w = in->width;   c->src_h = in->height;   c->src_format = in->format;
            c->dst_w = want.width;  c->dst_h = want.height;  c->dst_format = want.pix;
            c->flags = SWS_BICUBIC | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT | SWS_FULL_CHR_H_INP;
            c->threads = 0;
            // Måste anges före init: annars väljer swscale ren kopiering och hoppar över omfånget när formaten liknar varandra.
            c->src_range = in_full;
            c->dst_range = out_full;
            check(sws_init_context(c, nullptr, nullptr), "Unsupported pixel format conversion");
            const int* coef = sws_getCoefficients(matrix);
            // Mellan två YUV-format kan matrisen bytas. Till och från RGB finns bara en matris.
            const bool both_yuv = !pix_is_rgb(in->format) && !pix_is_rgb(want.pix);
            // NotchLC har alltid BT.601-matris, även när källan är RGB i HD.
            if (pix_is_rgb(in->format) && want.matrix == AVCOL_SPC_SMPTE170M) coef = sws_getCoefficients(want.matrix);
            const int* out_coef = both_yuv ? sws_getCoefficients(wlc2ff::effective_matrix(want.matrix, want.height)) : coef;
            sws_setColorspaceDetails(c, coef, in_full, out_coef, out_full, 0, 1 << 16, 1 << 16);
            key_ = {in->width, in->height, AVPixelFormat(in->format), in->color_range, matrix};
        }
        FramePtr out = new_frame();
        out->format = want.pix;
        out->width = want.width;
        out->height = want.height;
        check(av_frame_get_buffer(out.get(), 0), "Frame buffer");
        // Matris och omfång är redan satta på konverteraren ovan.
        check(sws_scale_frame(sws_.get(), out.get(), in.get()), "Color conversion");
        out->pts = in->pts;
        out->duration = in->duration;
        out->sample_aspect_ratio = in->sample_aspect_ratio;
        return out;
    }
private:
    std::unique_ptr<SwsContext, SwsFree> sws_;
    PictureFormat key_;
};

// ---------------------------------------------------------------- Utfil

struct AudioOutput {
    CodecPtr enc;
    std::unique_ptr<SwrContext, SwrFree> swr;
    std::unique_ptr<AVAudioFifo, FifoFree> fifo;
    int64_t queued = 0; // samples in i kedjan
    int64_t sent = 0;   // samples till kodaren
    int chunk = 2048;
    AVStream* stream = nullptr;
    uint32_t wlc2_id = 0;
};

class Output {
public:
    Output(TargetCodec target, int quality) : target_(target), quality_(quality) {}
    ~Output() {
        if (fmt_) {
            if (fmt_->pb) avio_closep(&fmt_->pb);
            avformat_free_context(fmt_);
        }
    }
    std::vector<std::string> notes;

    void open(const std::string& path, const Source& src, const AVFrame& first) {
        is_wlc2_ = target_ == TargetCodec::WLC2;
        choose_format(first);
        src_tb_ = src.tb;
        if (is_wlc2_) open_wlc2(path, src, first); else open_mux(path, src, first);
    }

    void video(FramePtr in) {
        FramePtr f = conv_.convert(std::move(in), want_);
        f->color_primaries = primaries_;
        f->color_trc = trc_;
        f->colorspace = want_.matrix;
        f->color_range = want_.range;
        if (is_wlc2_) {
            wlc2fmt::Packet p;
            p.stream_id = 1;
            p.pts = f->pts;
            p.duration = f->duration;
            p.use_lz4 = true;
            p.predict = true;
            const int n = check(av_image_get_buffer_size(want_.pix, f->width, f->height, 1), "Frame size");
            p.bytes.resize(size_t(n));
            check(av_image_copy_to_buffer(p.bytes.data(), n, f->data, f->linesize, want_.pix, f->width, f->height, 1), "Frame packing");
            append(p);
            return;
        }
        if (venc_) {
            encode(venc_.get(), f.get(), vstream_);
            return;
        }
        // WLC1, HAP, NotchLC och DXV kodas av våra egna kodare.
        std::vector<uint8_t> data;
        bool ok;
        if (target_ == TargetCodec::WLC1) {
            wlc1::Header h = wlc1ff::header_for(want_.pix, f->width, f->height);
            h.primaries = uint8_t(primaries_);
            h.transfer = uint8_t(trc_);
            h.matrix = uint8_t(want_.matrix);
            h.range = uint8_t(want_.range);
            h.chroma_location = uint8_t(chroma_location_);
            const ptrdiff_t stride[4] = {f->linesize[0], f->linesize[1], f->linesize[2], f->linesize[3]};
            ok = wlc1::encode(h, f->data, stride, quality_, data);
        } else if (target_ == TargetCodec::NotchLC) {
            const uint8_t* const planes[4] = {f->data[0], f->data[1], f->data[2], alpha_ ? f->data[3] : nullptr};
            const ptrdiff_t stride[4] = {f->linesize[0], f->linesize[1], f->linesize[2], f->linesize[3]};
            ok = notchlc::encode(uint32_t(f->width), uint32_t(f->height), planes, stride, data);
        } else if (is_dxv(target_)) {
            const auto texture = target_ == TargetCodec::DXV ? wlcdxv::Texture::DXT1 : target_ == TargetCodec::DXVAlpha ? wlcdxv::Texture::DXT5
                               : target_ == TargetCodec::DXVHQ ? wlcdxv::Texture::YCG6 : wlcdxv::Texture::YG10;
            ok = wlcdxv::encode_frame(f->data[0], size_t(f->linesize[0]), uint32_t(f->width), uint32_t(f->height), texture, data);
        } else {
            ok = wlchap::encode_frame(f->data[0], size_t(f->linesize[0]), f->width, f->height,
                                      target_ == TargetCodec::HAPAlpha, data);
        }
        if (!ok) throw Error("Video encoding failed");
        PacketPtr p = new_packet();
        check(av_new_packet(p.get(), int(data.size())), "Packet");
        std::memcpy(p->data, data.data(), data.size());
        p->pts = p->dts = f->pts;
        p->duration = f->duration;
        p->flags |= AV_PKT_FLAG_KEY;
        mux(p.get(), src_tb_, vstream_);
    }

    void audio(int track, const AVFrame* f) {
        AudioOutput& a = audio_[size_t(track)];
        const int rate = a.enc->sample_rate;
        // Fyll luckor med tystnad så att ljudet alltid ligger i synk med bilden.
        if (f->pts != AV_NOPTS_VALUE) {
            const int64_t at = av_rescale(f->pts, rate, f->sample_rate);
            const int64_t gap = at - a.queued;
            if (gap > (a.queued ? rate / 20 : 0)) {
                if (gap > int64_t(rate) * 3600 * 24) throw Error("Invalid audio timestamps");
                push_silence(a, gap);
            }
        }
        convert_audio(a, f);
        drain_fifo(a, false);
    }

    void finish() {
        if (venc_) encode(venc_.get(), nullptr, vstream_);
        for (auto& a : audio_) {
            convert_audio(a, nullptr);
            drain_fifo(a, true);
            encode_audio(a, nullptr);
        }
        if (is_wlc2_) {
            std::string e;
            if (!writer_.close(e)) throw Error("WLC2: " + e);
            return;
        }
        check(av_write_trailer(fmt_), "Could not finalize output file");
        check(avio_closep(&fmt_->pb), "Could not finalize output file");
    }

private:
    TargetCodec target_;
    int quality_;
    bool is_wlc2_ = false, alpha_ = false;
    PictureFormat want_;
    AVColorPrimaries primaries_ = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic trc_ = AVCOL_TRC_UNSPECIFIED;
    AVChromaLocation chroma_location_ = AVCHROMA_LOC_UNSPECIFIED;
    Converter conv_;
    AVRational src_tb_{1, 30};
    AVFormatContext* fmt_ = nullptr;
    AVStream* vstream_ = nullptr;
    CodecPtr venc_;
    std::vector<AudioOutput> audio_;
    wlc2fmt::StreamWriter writer_;
    wlc2fmt::Stream vdesc_;

    void choose_format(const AVFrame& f) {
        const bool src_alpha = pix_has_alpha(f.format), src_rgb = pix_is_rgb(f.format);
        want_.width = f.width;
        want_.height = f.height;
        want_.range = AVCOL_RANGE_MPEG;
        primaries_ = f.color_primaries;
        trc_ = f.color_trc;
        chroma_location_ = f.chroma_location;
        const auto src = AVPixelFormat(f.format);
        // Närmaste format som codecen kan lagra. Finns källans eget format behålls det orört.
        auto closest = [&](std::vector<AVPixelFormat> list, const char* name) {
            want_.range = f.color_range;
            if (std::find(list.begin(), list.end(), src) != list.end()) return src;
            list.push_back(AV_PIX_FMT_NONE);
            int loss = 0;
            const AVPixelFormat best = avcodec_find_best_pix_fmt_of_list(list.data(), src, src_alpha, &loss);
            if (best == AV_PIX_FMT_NONE) throw Error(std::string("Pixel format not supported by ") + name);
            if (loss & (FF_LOSS_RESOLUTION | FF_LOSS_DEPTH | FF_LOSS_COLORSPACE | FF_LOSS_ALPHA | FF_LOSS_CHROMA))
                notes.push_back(std::string("not bit-exact, ") + av_get_pix_fmt_name(src) + " stored as " + av_get_pix_fmt_name(best));
            return best;
        };
        switch (target_) {
            case TargetCodec::WLC1:
                want_.pix = closest({std::begin(wlc1ff::PIXELS), std::end(wlc1ff::PIXELS)}, "WLC1");
                break;
            case TargetCodec::HAP:
            case TargetCodec::HAPAlpha:
            case TargetCodec::DXV:
            case TargetCodec::DXVAlpha:
            case TargetCodec::DXVHQ:
            case TargetCodec::DXVHQAlpha:  want_.pix = AV_PIX_FMT_RGBA; break;
            case TargetCodec::ProRes4444:  want_.pix = src_alpha ? AV_PIX_FMT_YUVA444P10LE : AV_PIX_FMT_YUV444P10LE; break;
            case TargetCodec::ProRes422HQ: want_.pix = AV_PIX_FMT_YUV422P10LE; break;
            case TargetCodec::H264:
                want_.pix = AV_PIX_FMT_YUV420P;
                if (f.width < 2 || f.height < 2) throw Error("Picture too small for H.264");
                want_.width &= ~1;
                want_.height &= ~1;
                break;
            case TargetCodec::WLC2: {
                std::vector<AVPixelFormat> list;
                for (const auto& m : wlc2ff::PIXELS) list.push_back(m.av);
                want_.pix = closest(std::move(list), "WLC2");
                break;
            }
            case TargetCodec::NotchLC:
                want_.pix = src_alpha ? AV_PIX_FMT_YUVA444P12LE : AV_PIX_FMT_YUV444P12LE;
                want_.range = AVCOL_RANGE_JPEG;
                break;
            case TargetCodec::Count: throw Error("Unknown output format");
        }
        // Taggen följer källan. Gick konverteringen via RGB anges matrisen som faktiskt användes.
        const bool crossed = src_rgb != pix_is_rgb(want_.pix);
        want_.matrix = crossed ? wlc2ff::effective_matrix(f.colorspace, f.height) : f.colorspace;
        // NotchLC har BT.601-matris även i HD. ProRes, HAP, DXV och H.264 får BT.709 där, som andra program räknar med. (I HAP och DXV är det bara en märkning.)
        if ((target_ == TargetCodec::ProRes4444 || target_ == TargetCodec::ProRes422HQ || target_ == TargetCodec::HAP ||
             target_ == TargetCodec::HAPAlpha || is_dxv(target_) || target_ == TargetCodec::H264) &&
            !src_rgb && f.colorspace == AVCOL_SPC_SMPTE170M && f.color_range == AVCOL_RANGE_JPEG && f.height > 576)
            want_.matrix = AVCOL_SPC_BT709;
        // RGB-källor märks på samma sätt, inte med matrisen "RGB", som mediaprogram inte väntar sig i de här filerna.
        if (is_dxv(target_) || target_ == TargetCodec::HAP || target_ == TargetCodec::HAPAlpha) want_.matrix = wlc2ff::effective_matrix(want_.matrix, f.height);
        if (target_ == TargetCodec::NotchLC) want_.matrix = AVCOL_SPC_SMPTE170M;
        if (pix_is_rgb(want_.pix) && !is_wlc2_ && target_ != TargetCodec::WLC1) want_.range = AVCOL_RANGE_UNSPECIFIED;
        alpha_ = src_alpha && pix_has_alpha(want_.pix);
        if (src_alpha && (drops_alpha(target_) || !pix_has_alpha(want_.pix)))
            notes.push_back("alpha not stored in this format");
    }

    void open_wlc2(const std::string& path, const Source& src, const AVFrame& first) {
        wlc2fmt::Stream v;
        v.id = 1;
        v.width = uint32_t(want_.width);
        v.height = uint32_t(want_.height);
        if (!wlc2ff::from_av(want_.pix, v.pixel)) throw Error("Pixel format not supported by WLC2");
        v.time_num = uint32_t(src.tb.num);
        v.time_den = uint32_t(src.tb.den);
        v.color.primaries = uint16_t(primaries_);
        v.color.transfer = uint16_t(trc_);
        v.color.matrix = uint16_t(want_.matrix);
        v.color.range = uint16_t(want_.range);
        v.color.chroma_location = uint16_t(first.chroma_location);
        v.hdr = src.hdr;
        const AVPixFmtDescriptor* d = pix_desc(want_.pix);
        int line[4]{};
        check(av_image_fill_linesizes(line, want_.pix, want_.width), "Plane layout");
        const int planes = av_pix_fmt_count_planes(want_.pix);
        for (int i = 0; i < planes; ++i) {
            const bool chroma = i == 1 || i == 2;
            v.planes.push_back({uint32_t(AV_CEIL_RSHIFT(want_.width, chroma ? d->log2_chroma_w : 0)),
                                uint32_t(AV_CEIL_RSHIFT(want_.height, chroma ? d->log2_chroma_h : 0)), uint32_t(line[i])});
        }
        vdesc_ = v;
        std::vector<wlc2fmt::Stream> streams{v};
        for (const auto& in : src.audio) {
            AudioOutput a = open_audio(in);
            wlc2fmt::Stream s;
            s.id = a.wlc2_id = uint32_t(streams.size() + 1);
            s.kind = wlc2fmt::Kind::Audio;
            s.sample_rate = uint32_t(a.enc->sample_rate);
            s.time_num = 1;
            s.time_den = s.sample_rate;
            s.channels = uint16_t(a.enc->ch_layout.nb_channels);
            if (a.enc->ch_layout.order == AV_CHANNEL_ORDER_NATIVE) s.channel_mask = a.enc->ch_layout.u.mask;
            if (!wlc2ff::from_codec(a.enc->codec_id, s.sample)) throw Error("Audio format not supported by WLC2");
            streams.push_back(s);
            audio_.push_back(std::move(a));
        }
        std::string e;
        if (!writer_.open(path, streams, e)) throw Error("WLC2: " + e);
    }

    void open_mux(const std::string& path, const Source& src, const AVFrame& first) {
        const bool mp4 = target_ == TargetCodec::H264;
        check(avformat_alloc_output_context2(&fmt_, nullptr, mp4 ? "mp4" : "mov", path.c_str()), "Output container");
        fmt_->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL; // krävs för WLC1-taggen
        vstream_ = check_ptr(avformat_new_stream(fmt_, nullptr), "Output stream");
        vstream_->time_base = src.tb;
        vstream_->avg_frame_rate = src.fps;
        vstream_->sample_aspect_ratio = first.sample_aspect_ratio;
        AVCodecParameters* par = vstream_->codecpar;

        if (target_ == TargetCodec::WLC1 || target_ == TargetCodec::HAP || target_ == TargetCodec::HAPAlpha) {
            par->codec_type = AVMEDIA_TYPE_VIDEO;
            par->codec_id = target_ == TargetCodec::WLC1 ? AV_CODEC_ID_RAWVIDEO : AV_CODEC_ID_HAP;
            par->codec_tag = target_ == TargetCodec::WLC1 ? wlc::FOURCC_WLC1
                           : target_ == TargetCodec::HAP ? wlchap::TAG_HAP : wlchap::TAG_HAP_ALPHA;
            par->width = want_.width;
            par->height = want_.height;
            par->format = AV_PIX_FMT_RGBA;
            par->bits_per_coded_sample = alpha_ || target_ == TargetCodec::HAPAlpha ? 32 : 24;
            par->color_primaries = primaries_;
            par->color_trc = trc_;
            par->color_space = want_.matrix;
            par->sample_aspect_ratio = first.sample_aspect_ratio;
        } else if (is_dxv(target_)) { // samma uppgifter i filhuvudet som i Resolumes egna filer
            par->codec_type = AVMEDIA_TYPE_VIDEO;
            par->codec_id = AV_CODEC_ID_DXV;
            par->codec_tag = wlcdxv::TAG;
            par->width = want_.width;
            par->height = want_.height;
            par->format = AV_PIX_FMT_RGBA;
            par->bits_per_coded_sample = 32;
            par->color_primaries = primaries_;
            par->color_trc = trc_;
            par->color_space = want_.matrix;
            par->sample_aspect_ratio = first.sample_aspect_ratio;
            av_dict_set(&vstream_->metadata, "encoder", "DXV 3", 0);
        } else if (target_ == TargetCodec::NotchLC) { // samma uppgifter i filhuvudet som i Notchs egna filer
            par->codec_type = AVMEDIA_TYPE_VIDEO;
            par->codec_id = AV_CODEC_ID_NOTCHLC;
            par->codec_tag = MKTAG('n', 'c', 'l', 'c');
            par->width = want_.width;
            par->height = want_.height;
            av_dict_set(&vstream_->metadata, "encoder", "NotchLC", 0);
        } else {
            open_video_encoder(src, first);
        }
        for (const auto type : {AV_PKT_DATA_DISPLAYMATRIX, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, AV_PKT_DATA_CONTENT_LIGHT_LEVEL})
            copy_side_data(src, type);
        if (src.video && !mp4)
            if (const AVDictionaryEntry* tc = av_dict_get(src.video->metadata, "timecode", nullptr, 0))
                av_dict_set(&vstream_->metadata, "timecode", tc->value, 0);

        for (const auto& in : src.audio) {
            AudioOutput a = open_audio(in);
            a.stream = check_ptr(avformat_new_stream(fmt_, nullptr), "Audio stream");
            check(avcodec_parameters_from_context(a.stream->codecpar, a.enc.get()), "Audio parameters");
            a.stream->time_base = a.enc->time_base;
            if (in.stream) {
                a.stream->disposition = in.stream->disposition;
                for (const char* key : {"language", "title", "handler_name"})
                    if (const AVDictionaryEntry* t = av_dict_get(in.stream->metadata, key, nullptr, 0))
                        av_dict_set(&a.stream->metadata, key, t->value, 0);
            }
            audio_.push_back(std::move(a));
        }
        check(avio_open(&fmt_->pb, path.c_str(), AVIO_FLAG_WRITE), "Could not write output file");
        AVDictionary* opts = nullptr;
        if (mp4) av_dict_set(&opts, "movflags", "+faststart", 0);
        if (target_ == TargetCodec::NotchLC) av_dict_set(&opts, "movflags", "+faststart", 0);
        const int r = avformat_write_header(fmt_, &opts);
        av_dict_free(&opts);
        check(r, "Could not write container header");
    }

    void copy_side_data(const Source& src, AVPacketSideDataType type) {
        AVCodecParameters* out = vstream_->codecpar;
        auto add = [&](const void* data, size_t size) {
            AVPacketSideData* sd = av_packet_side_data_new(&out->coded_side_data, &out->nb_coded_side_data, type, size, 0);
            std::memcpy(check_ptr(sd, "Side data")->data, data, size);
        };
        if (type == AV_PKT_DATA_DISPLAYMATRIX) {
            if (!src.video) return;
            const auto* in = av_packet_side_data_get(src.video->codecpar->coded_side_data, src.video->codecpar->nb_coded_side_data, type);
            if (in) add(in->data, in->size);
        } else if (type == AV_PKT_DATA_MASTERING_DISPLAY_METADATA && src.hdr.mastering_present) {
            size_t size = 0;
            std::unique_ptr<AVMasteringDisplayMetadata, void (*)(void*)> m(av_mastering_display_metadata_alloc_size(&size), av_free);
            check_ptr(m.get(), "HDR metadata");
            for (int c = 0; c < 3; ++c) {
                m->display_primaries[c][0] = {src.hdr.primaries_x[c], 50000};
                m->display_primaries[c][1] = {src.hdr.primaries_y[c], 50000};
            }
            m->white_point[0] = {src.hdr.white_x, 50000};
            m->white_point[1] = {src.hdr.white_y, 50000};
            m->max_luminance = {int(src.hdr.max_luminance), 10000};
            m->min_luminance = {int(src.hdr.min_luminance), 10000};
            m->has_primaries = m->has_luminance = 1;
            add(m.get(), size);
        } else if (type == AV_PKT_DATA_CONTENT_LIGHT_LEVEL && src.hdr.light_present) {
            AVContentLightMetadata l{};
            l.MaxCLL = src.hdr.max_cll;
            l.MaxFALL = src.hdr.max_fall;
            add(&l, sizeof l);
        }
    }

    void open_video_encoder(const Source& src, const AVFrame& first) {
        const AVCodec* codec = nullptr;
        if (target_ == TargetCodec::H264) {
            for (const char* name : {"libx264", "h264_videotoolbox", "h264_mf"})
                if ((codec = avcodec_find_encoder_by_name(name))) break;
        } else {
            codec = avcodec_find_encoder_by_name("prores_ks");
        }
        if (!codec) throw Error("Encoder not available in this FFmpeg build");
        venc_.reset(check_ptr(avcodec_alloc_context3(codec), "Encoder allocation"));
        AVCodecContext* c = venc_.get();
        c->width = want_.width;
        c->height = want_.height;
        c->pix_fmt = want_.pix;
        c->time_base = src.tb;
        c->framerate = src.fps;
        c->sample_aspect_ratio = first.sample_aspect_ratio;
        c->color_primaries = primaries_;
        c->color_trc = trc_;
        c->colorspace = want_.matrix;
        c->color_range = want_.range;
        c->thread_count = 0;
        c->flags |= AV_CODEC_FLAG_FRAME_DURATION;
        if (fmt_->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (target_ == TargetCodec::H264) {
            c->gop_size = std::max(1, int(av_q2d(src.fps) + 0.5));
            if (!std::strcmp(codec->name, "libx264")) {
                av_opt_set(c->priv_data, "preset", "medium", 0);
                av_opt_set(c->priv_data, "crf", "18", 0);
            } else {
                c->bit_rate = int64_t(c->width) * c->height * 8;
            }
        } else {
            av_opt_set(c->priv_data, "profile", target_ == TargetCodec::ProRes4444 ? "4444" : "hq", 0);
            av_opt_set(c->priv_data, "vendor", "apl0", 0); // samma id som Apples kodare, för bästa kompatibilitet
        }
        check(avcodec_open2(c, codec, nullptr), "Could not open video encoder");
        check(avcodec_parameters_from_context(vstream_->codecpar, c), "Video parameters");
    }

    AudioOutput open_audio(const AudioInput& in) {
        AudioOutput a;
        const AVCodecContext* d = in.dec.get();
        AVCodecID id = AV_CODEC_ID_PCM_S24LE; // komprimerat ljud packas upp till 24 bitar
        const bool notch = target_ == TargetCodec::NotchLC; // disguise läser bara 16 bitar stereo i 44,1 eller 48 kHz, annars blir filmen tyst
        if (target_ == TargetCodec::H264) {
            id = AV_CODEC_ID_AAC;
        } else if (notch) {
            id = AV_CODEC_ID_PCM_S16LE;
        } else if (av_get_exact_bits_per_sample(in.codec) > 0) {
            // PCM behåller sitt bitdjup exakt.
            if (d->sample_fmt == AV_SAMPLE_FMT_FLT || d->sample_fmt == AV_SAMPLE_FMT_DBL) id = AV_CODEC_ID_PCM_F32LE;
            else if (av_get_exact_bits_per_sample(in.codec) <= 16) id = AV_CODEC_ID_PCM_S16LE;
            else if (av_get_exact_bits_per_sample(in.codec) == 32) id = AV_CODEC_ID_PCM_S32LE;
        }
        const AVCodec* codec = avcodec_find_encoder(id);
        a.enc.reset(check_ptr(avcodec_alloc_context3(check_ptr(codec, "Audio encoder lookup")), "Audio encoder"));
        AVCodecContext* e = a.enc.get();
        e->sample_rate = d->sample_rate;
        check(av_channel_layout_copy(&e->ch_layout, &d->ch_layout), "Audio layout");
        const bool mono = notch && d->ch_layout.nb_channels == 1;
        if (notch) {
            if (e->sample_rate != 44100) e->sample_rate = 48000;
            if (mono) {
                av_channel_layout_uninit(&e->ch_layout);
                av_channel_layout_default(&e->ch_layout, 2);
            }
            // Mixas inte ner: kanalerna kan vara tidkod eller klick, som aldrig får hamna i huvudljudet.
            if (d->ch_layout.nb_channels > 2)
                notes.push_back("audio has " + std::to_string(d->ch_layout.nb_channels) + " channels, but some media servers only play stereo from video files");
        }
        e->sample_fmt = id == AV_CODEC_ID_AAC ? AV_SAMPLE_FMT_FLTP
                      : id == AV_CODEC_ID_PCM_F32LE ? AV_SAMPLE_FMT_FLT
                      : id == AV_CODEC_ID_PCM_S16LE ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
        if (id == AV_CODEC_ID_AAC) {
            const int n = e->ch_layout.nb_channels;
            if (n > 8) throw Error("H.264/AAC supports max 8 channels per audio track");
            static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000};
            if (std::find(std::begin(rates), std::end(rates), e->sample_rate) == std::end(rates)) e->sample_rate = 48000;
            e->bit_rate = n == 1 ? 192000 : int64_t(n) * 160000;
        }
        e->time_base = {1, e->sample_rate};
        if (fmt_ && (fmt_->oformat->flags & AVFMT_GLOBALHEADER)) e->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        check(avcodec_open2(e, codec, nullptr), "Could not open audio encoder");
        if (e->frame_size > 0) a.chunk = e->frame_size;

        SwrContext* swr = nullptr;
        check(swr_alloc_set_opts2(&swr, &e->ch_layout, e->sample_fmt, e->sample_rate,
                                  &d->ch_layout, d->sample_fmt, d->sample_rate, 0, nullptr), "Audio converter");
        a.swr.reset(swr);
        if (mono) { // samma nivå i båda kanalerna, i stället för 3 dB lägre
            const double both[2] = {1.0, 1.0};
            check(swr_set_matrix(swr, both, 1), "Audio converter");
        }
        check(swr_init(swr), "Audio converter");
        a.fifo.reset(check_ptr(av_audio_fifo_alloc(e->sample_fmt, e->ch_layout.nb_channels, a.chunk * 2), "Audio buffer"));
        return a;
    }

    FramePtr audio_frame(const AudioOutput& a, int samples) {
        FramePtr f = new_frame();
        f->format = a.enc->sample_fmt;
        f->sample_rate = a.enc->sample_rate;
        f->nb_samples = samples;
        check(av_channel_layout_copy(&f->ch_layout, &a.enc->ch_layout), "Audio layout");
        check(av_frame_get_buffer(f.get(), 0), "Audio buffer");
        return f;
    }

    void push_silence(AudioOutput& a, int64_t samples) {
        while (samples > 0) {
            const int n = int(std::min<int64_t>(samples, 48000));
            FramePtr f = audio_frame(a, n);
            av_samples_set_silence(f->extended_data, 0, n, a.enc->ch_layout.nb_channels, a.enc->sample_fmt);
            check(av_audio_fifo_write(a.fifo.get(), reinterpret_cast<void**>(f->extended_data), n), "Audio buffer");
            a.queued += n;
            samples -= n;
            drain_fifo(a, false);
        }
    }

    void convert_audio(AudioOutput& a, const AVFrame* in) {
        const int max = check(swr_get_out_samples(a.swr.get(), in ? in->nb_samples : 0), "Audio conversion");
        if (max <= 0) return;
        FramePtr f = audio_frame(a, max);
        const int n = check(swr_convert(a.swr.get(), f->extended_data, max,
                                        in ? const_cast<const uint8_t**>(in->extended_data) : nullptr, in ? in->nb_samples : 0), "Audio conversion");
        if (n > 0) check(av_audio_fifo_write(a.fifo.get(), reinterpret_cast<void**>(f->extended_data), n), "Audio buffer");
        a.queued += n;
    }

    void drain_fifo(AudioOutput& a, bool all) {
        int have;
        while ((have = av_audio_fifo_size(a.fifo.get())) >= a.chunk || (all && have > 0)) {
            const int n = std::min(have, a.chunk);
            FramePtr f = audio_frame(a, n);
            check(av_audio_fifo_read(a.fifo.get(), reinterpret_cast<void**>(f->extended_data), n), "Audio buffer");
            f->pts = a.sent;
            a.sent += n;
            encode_audio(a, f.get());
        }
    }

    void encode_audio(AudioOutput& a, const AVFrame* f) {
        if (!is_wlc2_) { encode(a.enc.get(), f, a.stream); return; }
        each_packet(a.enc.get(), f, [&](AVPacket* p) {
            wlc2fmt::Packet out;
            out.stream_id = a.wlc2_id;
            out.pts = p->pts;
            out.duration = p->duration;
            out.bytes.assign(p->data, p->data + p->size);
            append(out); // ljud lagras okomprimerat
        });
    }

    template <class Fn> void each_packet(AVCodecContext* enc, const AVFrame* f, Fn&& fn) {
        check(avcodec_send_frame(enc, f), "Encoding failed");
        PacketPtr p = new_packet();
        int r;
        while ((r = avcodec_receive_packet(enc, p.get())) >= 0) {
            fn(p.get());
            av_packet_unref(p.get());
        }
        if (r != AVERROR(EAGAIN) && r != AVERROR_EOF) check(r, "Encoding failed");
    }

    void encode(AVCodecContext* enc, const AVFrame* f, AVStream* st) {
        each_packet(enc, f, [&](AVPacket* p) { mux(p, enc->time_base, st); });
    }

    void mux(AVPacket* p, AVRational tb, AVStream* st) {
        av_packet_rescale_ts(p, tb, st->time_base);
        p->stream_index = st->index;
        check(av_interleaved_write_frame(fmt_, p), "Write error (disk full?)");
    }

    void append(const wlc2fmt::Packet& p) {
        std::string e;
        if (!writer_.append(p, e)) throw Error("WLC2: " + e);
    }
};

} // namespace

TranscodeResult transcode_file(const TranscodeOptions& o) {
    TranscodeResult res;
    const std::string partial = o.output + ".partial";
    std::error_code ec;
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::max(0.001, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()); };
    auto canceled = [&] { return o.cancel && o.cancel->load(); };
    bool created = false;
    try {
        if (fs::equivalent(o.input, o.output, ec)) throw Error("Input and output are the same file");
        if (o.progress) o.progress(0.0f, "Opening file...");
        Source src;
        src.open(o.input);
        res.audio_tracks = int(src.audio.size());

        // Utformatet bestäms av den första riktiga bildrutan, inte av vad filhuvudet påstår.
        std::deque<Event> early;
        Event ev;
        bool found = false;
        while (!found && !canceled() && src.next(ev)) {
            found = ev.track < 0;
            early.push_back(std::move(ev));
        }
        if (canceled()) throw Error("Canceled by user");
        if (!found) throw Error("No video frames could be decoded");
        res.has_alpha = pix_has_alpha(early.back().frame->format);

        Output out(o.target, o.wlc1_quality);
        created = true;
        out.open(partial, src, *early.back().frame);

        for (;;) {
            if (canceled()) throw Error("Canceled by user");
            if (!early.empty()) { ev = std::move(early.front()); early.pop_front(); }
            else if (!src.next(ev)) break;
            if (ev.track >= 0) { out.audio(ev.track, ev.frame.get()); continue; }
            out.video(std::move(ev.frame));
            ++res.frames;
            if (o.progress) {
                const auto total = src.estimated_frames;
                o.progress(total > 0 ? std::min(0.99f, float(res.frames) / float(total)) : 0.5f,
                           "Encoding frame " + std::to_string(res.frames) + (total > 0 ? " / " + std::to_string(total) : "") +
                           " (" + std::to_string(int(res.frames / elapsed())) + " fps)");
            }
        }
        out.finish();
        fs::rename(partial, o.output);

        char secs[32];
        std::snprintf(secs, sizeof secs, "%.1f", elapsed());
        res.message = "Done! " + std::to_string(res.frames) + " frames in " + secs + "s | Alpha: " +
                      (res.has_alpha ? "YES" : "NO") + " | Audio tracks: " + std::to_string(res.audio_tracks);
        if (src.damaged) out.notes.push_back(std::to_string(src.damaged) + " damaged packets skipped");
        for (const auto& n : out.notes) res.message += " | Note: " + n;
        res.ok = true;
    } catch (const std::exception& e) {
        res.message = canceled() ? "Canceled by user." : std::string("Error: ") + e.what();
    }
    if (!res.ok && created) fs::remove(partial, ec); // lämna aldrig en halv fil
    return res;
}
