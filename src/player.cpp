#include "crash_log_ffmpeg.h"
#include "wlc.h"
#include "wlc2_ffmpeg.h"
#include "player_audio.h"

#include "control.h"
#include "deep_screen.h"
#include "gl_api.h"
#if defined(_WIN32)
#include <windows.h>
#endif

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/pixdesc.h>
#include <libavutil/imgutils.h>
#include <libavutil/channel_layout.h>
}


#include <iostream>
#include <fstream>
#include <vector>
#include <deque>
#include <string>
#include <filesystem>
#include <chrono>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <mutex>
#include <thread>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <memory>

namespace fs = std::filesystem;

// Processortid för hela programmet. På Windows räknar std::clock verklig tid i stället.
static double cpu_seconds() {
#if defined(_WIN32)
    FILETIME made, ended, kernel, user;
    GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user);
    auto sec = [](const FILETIME& t) { return double(uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime) * 1e-7; };
    return sec(kernel) + sec(user);
#else
    return double(std::clock()) / CLOCKS_PER_SEC;
#endif
}

struct AudioStreamItem {
    int track_number = 1;
    int sample_rate = 0;
    std::string label;
    bool selected = false;
};

struct ClipInfo {
    std::string file_path;
    std::string filename;
    uint64_t file_size_bytes = 0;
    std::string codec_label = "None";
    int width = 0;
    int height = 0;
    int bit_depth = 0;
    std::string color_space;
    int audio_sample_rate_hz = 0;
    double fps = 30.0;
    double actual_fps = 0.0;
    double duration_sec = 0.0;
    int64_t total_frames = 0;
    int64_t current_frame = 0;
    bool has_alpha = false;
};

struct LogoTexture {
    GLuint id = 0;
    int width = 0;
    int height = 0;
};

// Ett bildplan som laddas upp orört till grafikkortet.
struct PlaneView {
    const uint8_t* data = nullptr;
    int width = 0, height = 0, stride = 0;
    int components = 1;      // 1, 3 eller 4 per pixel
    int bytes_per_sample = 1;
};

enum class PictureKind { RGBA, YUV, GBR };

struct DecodedVideoFrame {
    int width = 0;
    int height = 0;
    PictureKind kind = PictureKind::RGBA;
    int depth = 8;
    bool has_alpha = false;
    bool full_range = false;
    bool yuv_file = false;                // filen är YUV, även om bilden konverterats till RGB
    bool chroma_left = false;             // horisontellt halverad kroma, vänsterplacerad
    AVColorSpace matrix = AVCOL_SPC_BT709;
    AVColorSpace stated_matrix = AVCOL_SPC_UNSPECIFIED; // som det står i filen
    AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic transfer = AVCOL_TRC_UNSPECIFIED;
    std::vector<PlaneView> planes;
    std::vector<uint8_t> bytes;           // äger pixlarna (eller WLC1-bufferten) ...
    std::shared_ptr<AVFrame> av;          // ... eller så gör FFmpeg det
    wlc1::Header wlc1;                    // gäller när is_wlc1_buffer är satt
    bool is_wlc1_buffer = false;          // bytes avkodas av grafikkortet
    double pts = 0, duration = 0;         // sekunder från klippets början
    double at = 0;                        // när bilden ska visas på den löpande tidslinjen
    bool loop_start = false;              // första bilden i ett nytt varv
};

struct PlayerState {
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec_ctx = nullptr;
    SwsContext* sws_ctx = nullptr;
    int sws_key[3] = {0, 0, -1};
    int video_stream_idx = -1;
    bool is_wlc1 = false;
    bool is_notchlc = false;
    std::vector<uint8_t> notch_buffer;    // skyddas av media_mtx
    bool is_wlc2_stream = false;
    bool media_open = false;
    bool draining = false;
    double start_sec = 0;

    wlc2fmt::StreamReader stream_reader;
    wlc2fmt::Stream stream_video;
    size_t stream_packet_cursor = 0;

    AudioEngine audio;
    bool audio_running = false;
    std::vector<AudioStreamItem> audio_tracks;

    // Bakgrundsavkodning. media_mtx skyddar filen och avkodaren, queue_mtx bara kön,
    // så att gränssnittet aldrig behöver vänta på en avkodning.
    std::mutex media_mtx;
    std::mutex queue_mtx;
    std::thread decode_thread;
    std::atomic<bool> stop_decode_thread{false};
    std::deque<DecodedVideoFrame> frame_queue;
    bool end_of_media = false;            // skyddas av queue_mtx
    double decoded_until = 0;             // skyddas av media_mtx
    int64_t lap = 0;                      // varvet som avkodas (media_mtx)
    std::atomic<double> lap_len{0};       // ett varv i sekunder: varv n börjar vid n * lap_len, i ljud och bild
    bool finished = false;                // stannade vid klippets slut
    bool cued = false;                    // bildkön är fylld, så att klockan kan starta utan tapp
    static constexpr size_t MAX_QUEUED_FRAMES = 6;
    std::mutex spare_mtx;                 // skyddar bara spare_buffers, tas alltid sist
    std::vector<std::vector<uint8_t>> spare_buffers; // återanvänds i stället för nytt minne per bild

    // Faktisk uppspelnings-FPS
    std::deque<std::chrono::steady_clock::time_point> presented_frame_times;
    uint64_t presented = 0, dropped = 0;
    double worst_sync = 0, worst_gap = 0;

    // Diskläshastighet (MB/s), uppdateras ca 1 gång/sekund
    std::atomic<uint64_t> io_bytes{0};
    uint64_t last_io_bytes_seen = 0;
    std::chrono::steady_clock::time_point last_disk_update = std::chrono::steady_clock::now();
    double disk_mb_per_sec = 0.0;

    GLuint video_tex[4] = {0, 0, 0, 0};
    int video_tex_spec[4][4] = {};
    GLuint upload_buf[4][3] = {};         // roterande buffertar, så att GPU:n hämtar bilden i bakgrunden
    unsigned upload_turn = 0;
    // WLC1-avkodning på grafikkortet
    GLuint wlc1_prog = 0, wlc1_vao = 0, wlc1_fbo = 0;
    GLuint wlc1_buf[3] = {}, wlc1_tex[3][2] = {};
    bool has_picture = false;
    DecodedVideoFrame shown;              // beskrivning av bilden på skärmen (utan pixlar)

    LogoTexture logo;
    ClipInfo info;

    std::atomic<bool> is_playing{true};
    std::atomic<bool> loop_enabled{true};
    bool inspector_open = false;
    bool audio_menu_open = false;
    bool dragging_scrubber = false;
    float pending_seek = -1.0f;

    std::chrono::steady_clock::time_point last_mouse_move = std::chrono::steady_clock::now();
};

struct RectF {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

static bool point_in_rect(float mx, float my, const RectF& r) {
    return mx >= r.x && mx <= (r.x + r.w) && my >= r.y && my <= (r.y + r.h);
}

static std::string find_logo_asset_path() {
    std::vector<fs::path> candidates;
    candidates.push_back(fs::path("logo.png"));
    candidates.push_back(fs::path("../logo.png"));

    char* base_c = SDL_GetBasePath();
    if (base_c) {
        fs::path base_p(base_c);
        SDL_free(base_c);
        candidates.push_back(base_p / "logo.png");
        candidates.push_back(base_p / "../Resources/logo.png");
    }

    std::error_code ec;
    for (const auto& c : candidates) {
        if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
            return c.string();
        }
    }
    return {};
}

static const uint8_t* glyph_5x7(char c) {
    static const uint8_t space[7]   = {0,0,0,0,0,0,0};
    static const uint8_t a_ch[7]    = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t b_ch[7]    = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
    static const uint8_t c_ch[7]    = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
    static const uint8_t d_ch[7]    = {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E};
    static const uint8_t e_ch[7]    = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t f_ch[7]    = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t g_ch[7]    = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
    static const uint8_t h_ch[7]    = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t i_ch[7]    = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t k_ch[7]    = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t l_ch[7]    = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t m_ch[7]    = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t n_ch[7]    = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
    static const uint8_t o_ch[7]    = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t p_ch[7]    = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t r_ch[7]    = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t s_ch[7]    = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t t_ch[7]    = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t u_ch[7]    = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t v_ch[7]    = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
    static const uint8_t w_ch[7]    = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
    static const uint8_t x_ch[7]    = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t y_ch[7]    = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
    static const uint8_t z_ch[7]    = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
    static const uint8_t d0[7]      = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
    static const uint8_t d1[7]      = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t d2[7]      = {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F};
    static const uint8_t d3[7]      = {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E};
    static const uint8_t d4[7]      = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
    static const uint8_t d5[7]      = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
    static const uint8_t d6[7]      = {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E};
    static const uint8_t d7[7]      = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
    static const uint8_t d8[7]      = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
    static const uint8_t d9[7]      = {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E};
    static const uint8_t colon[7]   = {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
    static const uint8_t slash[7]   = {0x01,0x02,0x04,0x08,0x10,0x00,0x00};
    static const uint8_t dot[7]     = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
    static const uint8_t comma[7]   = {0x00,0x00,0x00,0x00,0x00,0x0C,0x08};
    static const uint8_t dash[7]    = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    static const uint8_t amp_ch[7]  = {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D};
    static const uint8_t brk_l[7]   = {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E};
    static const uint8_t brk_r[7]   = {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E};
    static const uint8_t par_l[7]   = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const uint8_t par_r[7]   = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};

    static const uint8_t j_ch[7]    = {0x07,0x02,0x02,0x02,0x02,0x12,0x0C};
    static const uint8_t q_ch[7]    = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
    static const uint8_t under[7]   = {0x00,0x00,0x00,0x00,0x00,0x00,0x1F};
    static const uint8_t plus[7]    = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
    static const uint8_t ring_a[7]  = {0x04,0x0A,0x04,0x0E,0x11,0x1F,0x11};
    static const uint8_t dots_a[7]  = {0x0A,0x00,0x0E,0x11,0x1F,0x11,0x11};
    static const uint8_t dots_o[7]  = {0x0A,0x00,0x0E,0x11,0x11,0x11,0x0E};

    switch (std::toupper(static_cast<unsigned char>(c))) {
        case 'J': return j_ch;
        case 'Q': return q_ch;
        case '_': return under;
        case '+': return plus;
        case 1:   return ring_a; // se ui_text
        case 2:   return dots_a;
        case 3:   return dots_o;
        case 'A': return a_ch;
        case 'B': return b_ch;
        case 'C': return c_ch;
        case 'D': return d_ch;
        case 'E': return e_ch;
        case 'F': return f_ch;
        case 'G': return g_ch;
        case 'H': return h_ch;
        case 'I': return i_ch;
        case 'K': return k_ch;
        case 'L': return l_ch;
        case 'M': return m_ch;
        case 'N': return n_ch;
        case 'O': return o_ch;
        case 'P': return p_ch;
        case 'R': return r_ch;
        case 'S': return s_ch;
        case 'T': return t_ch;
        case 'U': return u_ch;
        case 'V': return v_ch;
        case 'W': return w_ch;
        case 'X': return x_ch;
        case 'Y': return y_ch;
        case 'Z': return z_ch;
        case '0': return d0;
        case '1': return d1;
        case '2': return d2;
        case '3': return d3;
        case '4': return d4;
        case '5': return d5;
        case '6': return d6;
        case '7': return d7;
        case '8': return d8;
        case '9': return d9;
        case ':': return colon;
        case '/': return slash;
        case '.': return dot;
        case ',': return comma;
        case '-': return dash;
        case '&': return amp_ch;
        case '[': return brk_l;
        case ']': return brk_r;
        case '(': return par_l;
        case ')': return par_r;
        default:  return space;
    }
}

// Filnamn är UTF-8, men texten ritas med ett tecken per byte. Å, Ä och Ö får egna koder. macOS skriver dem ofta som bokstav + prick.
static std::string ui_text(std::string s) {
    const std::pair<const char*, char> list[] = {
        {"\xC3\x85", 1}, {"\xC3\xA5", 1}, {"A\xCC\x8A", 1}, {"a\xCC\x8A", 1}, {"\xC3\x84", 2}, {"\xC3\xA4", 2}, {"A\xCC\x88", 2}, {"a\xCC\x88", 2},
        {"\xC3\x96", 3}, {"\xC3\xB6", 3}, {"O\xCC\x88", 3}, {"o\xCC\x88", 3}};
    for (const auto& [from, to] : list)
        for (size_t at; (at = s.find(from)) != std::string::npos;) s.replace(at, std::strlen(from), 1, to);
    return s;
}

static std::string format_1_decimal(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f", v);
    return std::string(buf);
}

static std::string format_file_size(uint64_t bytes) {
    char buf[32];
    double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 1.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", gb);
    } else {
        double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        std::snprintf(buf, sizeof(buf), "%.1f MB", mb);
    }
    return std::string(buf);
}

static int detect_bit_depth(AVPixelFormat fmt, bool is_wlc1) {
    if (is_wlc1) return 8;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt);
    if (!desc || desc->nb_components <= 0) return 8;
    int depth = desc->comp[0].depth;
    if (depth > 12) return 16;
    if (depth == 12) return 12;
    if (depth >= 10) return 10;
    return 8;
}

static void refresh_active_audio_sample_rate(PlayerState& s) {
    int rate = 0;
    for (const auto& tr : s.audio_tracks) {
        if (tr.selected && tr.sample_rate > 0) {
            rate = tr.sample_rate;
            break;
        }
    }
    if (rate == 0) {
        for (const auto& tr : s.audio_tracks) {
            if (tr.sample_rate > 0) {
                rate = tr.sample_rate;
                break;
            }
        }
    }
    s.info.audio_sample_rate_hz = rate;
}

static void record_presented_frame(PlayerState& s) {
    auto now = std::chrono::steady_clock::now();
    if (!s.presented_frame_times.empty())
        s.worst_gap = std::max(s.worst_gap, std::chrono::duration<double>(now - s.presented_frame_times.back()).count());
    s.presented_frame_times.push_back(now);
    while (!s.presented_frame_times.empty() &&
           std::chrono::duration<double>(now - s.presented_frame_times.front()).count() > 1.0) {
        s.presented_frame_times.pop_front();
    }
    if (s.presented_frame_times.size() >= 2) {
        double span = std::chrono::duration<double>(
            s.presented_frame_times.back() - s.presented_frame_times.front()
        ).count();
        if (span > 0.05) {
            s.info.actual_fps = static_cast<double>(s.presented_frame_times.size() - 1) / span;
        }
    }
}

static bool poll_disk_throughput(PlayerState& s) {
    auto now = std::chrono::steady_clock::now();
    double elapsed_sec = std::chrono::duration<double>(now - s.last_disk_update).count();
    if (elapsed_sec < 1.0) return false;
    const uint64_t total = s.io_bytes.load();
    s.disk_mb_per_sec = total >= s.last_io_bytes_seen ? double(total - s.last_io_bytes_seen) / (1024.0 * 1024.0) / elapsed_sec : 0.0;
    s.last_io_bytes_seen = total;
    s.last_disk_update = now;
    return true;
}

static LogoTexture load_logo_file(const std::string& path) {
    LogoTexture tex{};
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) return tex;
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return tex;
    }

    int idx = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (idx < 0) {
        avformat_close_input(&fmt);
        return tex;
    }

    AVCodecParameters* par = fmt->streams[idx]->codecpar;
    const AVCodec* dec = avcodec_find_decoder(par->codec_id);
    if (!dec) {
        avformat_close_input(&fmt);
        return tex;
    }

    AVCodecContext* ctx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(ctx, par);
    if (avcodec_open2(ctx, dec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return tex;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool got_frame = false;

    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == idx) {
            if (avcodec_send_packet(ctx, pkt) >= 0 && avcodec_receive_frame(ctx, frame) >= 0) {
                got_frame = true;
                av_packet_unref(pkt);
                break;
            }
        }
        av_packet_unref(pkt);
    }

    if (got_frame) {
        tex.width = frame->width;
        tex.height = frame->height;
        std::vector<uint8_t> rgba(static_cast<size_t>(tex.width) * tex.height * 4);

        SwsContext* sws = sws_getContext(
            tex.width, tex.height, static_cast<AVPixelFormat>(frame->format),
            tex.width, tex.height, AV_PIX_FMT_RGBA,
            SWS_BICUBIC, nullptr, nullptr, nullptr
        );
        uint8_t* dst[1] = { rgba.data() };
        int stride[1] = { tex.width * 4 };
        sws_scale(sws, frame->data, frame->linesize, 0, tex.height, dst, stride);
        sws_freeContext(sws);

        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glGenTextures(1, &tex.id);
        glBindTexture(GL_TEXTURE_2D, tex.id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tex.width, tex.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);
    return tex;
}

static std::string detect_codec_label(const AVCodecParameters* par, bool is_wlc1) {
    if (is_wlc1) {
        return "WLC1";
    }
    const AVCodec* dec = avcodec_find_decoder(par->codec_id);
    if (dec && dec->name) {
        return dec->name;
    }
    return "Unknown";
}

static bool detect_alpha(AVPixelFormat fmt, bool is_wlc1) {
    if (is_wlc1) return false;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt);
    if (!desc) return false;
    return (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0;
}

static void stop_decoder_thread(PlayerState& s) {
    s.stop_decode_thread.store(true);
    if (s.decode_thread.joinable()) s.decode_thread.join();
}

static void close_media(PlayerState& s) {
    stop_decoder_thread(s);
    s.audio.close();
    s.audio_running = false;

    std::lock_guard<std::mutex> lock(s.media_mtx);
    {
        std::lock_guard<std::mutex> qlock(s.queue_mtx);
        s.frame_queue.clear();
        { std::lock_guard<std::mutex> b(s.spare_mtx); s.spare_buffers.clear(); }
        s.end_of_media = false;
    }
    s.presented_frame_times.clear();
    s.audio_tracks.clear();
    if (s.sws_ctx) { sws_freeContext(s.sws_ctx); s.sws_ctx = nullptr; }
    if (s.dec_ctx) avcodec_free_context(&s.dec_ctx);
    if (s.fmt) avformat_close_input(&s.fmt);
    s.stream_reader.close();
    s.stream_packet_cursor = 0;
    s.video_stream_idx = -1;
    s.is_wlc1 = s.is_notchlc = s.is_wlc2_stream = s.media_open = s.draining = false;
    s.start_sec = s.decoded_until = 0;
    s.lap = 0;
    s.lap_len = 0;
    s.finished = s.cued = false;
    s.pending_seek = -1.0f;
    s.has_picture = false;
    s.io_bytes = 0;
    s.last_io_bytes_seen = 0;
    s.disk_mb_per_sec = 0.0;
    s.info = ClipInfo{};
}

// Beskriver en planär FFmpeg-bild som texturplan. false = formatet måste konverteras på CPU.
static bool describe_planes(DecodedVideoFrame& out, AVPixelFormat fmt, uint8_t* const data[4], const int stride[4]) {
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(fmt);
    if (!d || (d->flags & (AV_PIX_FMT_FLAG_BE | AV_PIX_FMT_FLAG_FLOAT | AV_PIX_FMT_FLAG_PAL | AV_PIX_FMT_FLAG_BAYER | AV_PIX_FMT_FLAG_HWACCEL))) return false;
    const bool rgb = (d->flags & AV_PIX_FMT_FLAG_RGB) != 0;
    out.has_alpha = (d->flags & AV_PIX_FMT_FLAG_ALPHA) != 0;
    out.depth = d->comp[0].depth;
    out.planes.clear();
    if (fmt == AV_PIX_FMT_RGBA || fmt == AV_PIX_FMT_RGB24) {
        out.kind = PictureKind::RGBA;
        out.planes.push_back({data[0], out.width, out.height, stride[0], fmt == AV_PIX_FMT_RGBA ? 4 : 3, 1});
        return true;
    }
    if (d->nb_components < 3 || av_pix_fmt_count_planes(fmt) != d->nb_components) return false;
    const int bytes = out.depth > 8 ? 2 : 1;
    for (int i = 0; i < d->nb_components; ++i) {
        if (d->comp[i].shift || d->comp[i].step != bytes || d->comp[i].depth != out.depth) return false;
        const bool chroma = !rgb && (i == 1 || i == 2);
        out.planes.push_back({data[i], AV_CEIL_RSHIFT(out.width, chroma ? d->log2_chroma_w : 0),
                              AV_CEIL_RSHIFT(out.height, chroma ? d->log2_chroma_h : 0), stride[i], 1, bytes});
    }
    out.kind = rgb ? PictureKind::GBR : PictureKind::YUV;
    out.yuv_file = !rgb;
    out.chroma_left = !rgb && d->log2_chroma_w == 1;
    return true;
}

static void set_color(DecodedVideoFrame& out, AVColorSpace cs, AVColorRange range, AVChromaLocation loc, int primaries, int transfer) {
    out.stated_matrix = cs;
    out.primaries = static_cast<AVColorPrimaries>(primaries);
    out.transfer = static_cast<AVColorTransferCharacteristic>(transfer);
    out.matrix = wlc2ff::effective_matrix(cs, out.height);
    out.full_range = range == AVCOL_RANGE_JPEG;
    if (loc == AVCHROMA_LOC_CENTER || loc == AVCHROMA_LOC_TOP || loc == AVCHROMA_LOC_BOTTOM) out.chroma_left = false;
}

static bool is_full_range_format(int f) {
    return f == AV_PIX_FMT_YUVJ420P || f == AV_PIX_FMT_YUVJ422P || f == AV_PIX_FMT_YUVJ444P;
}

static bool picture_from_avframe(PlayerState& s, std::shared_ptr<AVFrame> f, DecodedVideoFrame& out) {
    out.width = f->width;
    out.height = f->height;
    const auto fmt = static_cast<AVPixelFormat>(f->format);
    if (describe_planes(out, fmt, f->data, f->linesize)) {
        set_color(out, f->colorspace, is_full_range_format(fmt) ? AVCOL_RANGE_JPEG : f->color_range, f->chroma_location, f->color_primaries, f->color_trc);
        out.av = std::move(f);
        return true;
    }
    // Ovanliga format (t.ex. NV12): konvertera på CPU med rätt färgmatris, till 16 bitar om filen har fler än 8.
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(fmt);
    const bool wide = d && d->comp[0].depth > 8;
    const AVPixelFormat to = wide ? AV_PIX_FMT_GBRAP16LE : AV_PIX_FMT_RGBA;
    if (!s.sws_ctx || s.sws_key[0] != f->width || s.sws_key[1] != f->height || s.sws_key[2] != f->format) {
        if (s.sws_ctx) sws_freeContext(s.sws_ctx);
        s.sws_ctx = sws_getContext(f->width, f->height, fmt, f->width, f->height, to, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!s.sws_ctx) return false;
        const int* coef = sws_getCoefficients(wlc2ff::effective_matrix(f->colorspace, f->height));
        sws_setColorspaceDetails(s.sws_ctx, coef, f->color_range == AVCOL_RANGE_JPEG, coef, 1, 0, 1 << 16, 1 << 16);
        s.sws_key[0] = f->width; s.sws_key[1] = f->height; s.sws_key[2] = f->format;
    }
    const size_t row = static_cast<size_t>(out.width) * (wide ? 2 : 4);
    out.bytes.resize(row * out.height * (wide ? 4 : 1));
    uint8_t* dst[4] = {out.bytes.data()};
    int lines[4] = {static_cast<int>(row)};
    for (int i = 1; wide && i < 4; ++i) { dst[i] = dst[i - 1] + row * out.height; lines[i] = lines[0]; }
    if (sws_scale(s.sws_ctx, f->data, f->linesize, 0, f->height, dst, lines) != f->height) return false;
    const bool alpha = d && (d->flags & AV_PIX_FMT_FLAG_ALPHA);
    if (!describe_planes(out, to, dst, lines)) return false;
    set_color(out, f->colorspace, f->color_range, f->chroma_location, f->color_primaries, f->color_trc);
    out.yuv_file = d && !(d->flags & AV_PIX_FMT_FLAG_RGB) && d->nb_components >= 3;
    out.has_alpha = alpha;
    return true;
}

enum class DecodeResult { Ok, End, Failed };

// Avkodar nästa bild i filen. Anroparen håller media_mtx.
static DecodeResult decode_next_locked(PlayerState& s, DecodedVideoFrame& out) {
    out = DecodedVideoFrame{};
    const double frame_sec = 1.0 / std::max(1.0, s.info.fps);
    auto finish = [&](int64_t pts, int64_t duration, AVRational tb) {
        out.pts = pts == AV_NOPTS_VALUE ? s.decoded_until : double(pts) * av_q2d(tb) - s.start_sec;
        out.duration = duration > 0 ? double(duration) * av_q2d(tb) : frame_sec;
        s.decoded_until = out.pts + out.duration;
        out.at = out.pts + double(s.lap) * s.lap_len;
        return DecodeResult::Ok;
    };

    if (s.is_wlc2_stream) {
        const auto& index = s.stream_reader.index();
        const auto& v = s.stream_video;
        while (s.stream_packet_cursor < index.size() && index[s.stream_packet_cursor].stream_id != v.id) ++s.stream_packet_cursor;
        if (s.stream_packet_cursor >= index.size()) return DecodeResult::End;
        wlc2fmt::Packet packet;
        std::string error;
        // Ingen kontrollsumma i realtid: den kostar mer än själva avkodningen.
        if (!s.stream_reader.packet(s.stream_packet_cursor++, packet, error, false)) {
            std::cerr << "WLC2: " << error << "\n";
            return DecodeResult::Failed;
        }
        s.io_bytes = s.stream_reader.payload_bytes_read();
        out.width = static_cast<int>(v.width);
        out.height = static_cast<int>(v.height);
        out.bytes = std::move(packet.bytes);
        uint8_t* data[4] = {};
        int stride[4] = {};
        size_t offset = 0;
        for (size_t i = 0; i < v.planes.size() && i < 4; ++i) {
            data[i] = out.bytes.data() + offset;
            stride[i] = static_cast<int>(v.planes[i].row_bytes);
            offset += static_cast<size_t>(v.planes[i].row_bytes) * v.planes[i].height;
        }
        if (offset != out.bytes.size() || !describe_planes(out, wlc2ff::to_av(v.pixel), data, stride)) return DecodeResult::Failed;
        for (size_t i = 0; i < out.planes.size(); ++i) {
            const auto& p = out.planes[i];
            if (i >= v.planes.size() || p.height > int(v.planes[i].height) || p.width * p.components * p.bytes_per_sample > p.stride) return DecodeResult::Failed;
        }
        set_color(out, AVColorSpace(v.color.matrix), AVColorRange(v.color.range), AVChromaLocation(v.color.chroma_location), v.color.primaries, v.color.transfer);
        return finish(packet.pts, packet.duration, AVRational{int(v.time_num), int(v.time_den)});
    }

    if (!s.fmt || s.video_stream_idx < 0) return DecodeResult::Failed;
    const AVRational tb = s.fmt->streams[s.video_stream_idx]->time_base;
    static thread_local std::unique_ptr<AVPacket, void (*)(AVPacket*)> pkt(av_packet_alloc(), [](AVPacket* p) { av_packet_free(&p); });
    for (;;) {
        if (s.dec_ctx) {
            std::shared_ptr<AVFrame> f(av_frame_alloc(), [](AVFrame* p) { av_frame_free(&p); });
            const int r = avcodec_receive_frame(s.dec_ctx, f.get());
            if (r >= 0) {
                const int64_t pts = f->best_effort_timestamp, dur = f->duration;
                return dxvff::to_rgb(*f) && picture_from_avframe(s, std::move(f), out) ? finish(pts, dur, tb) : DecodeResult::Failed;
            }
            if (r == AVERROR_EOF || s.draining) return DecodeResult::End;
        }
        const int r = av_read_frame(s.fmt, pkt.get());
        if (r < 0) {
            if (!s.dec_ctx) return DecodeResult::End;
            s.draining = true; // hämta de sista bilderna ur avkodaren
            avcodec_send_packet(s.dec_ctx, nullptr);
            continue;
        }
        if (s.fmt->pb) s.io_bytes = static_cast<uint64_t>(s.fmt->pb->bytes_read);
        if (pkt->stream_index != s.video_stream_idx) { av_packet_unref(pkt.get()); continue; }
        if (s.is_notchlc) {
            std::shared_ptr<AVFrame> f(av_frame_alloc(), [](AVFrame* p) { av_frame_free(&p); });
            const bool ok = f && notchff::decode(*pkt, s.notch_buffer, *f);
            const int64_t pts = pkt->pts, dur = pkt->duration;
            av_packet_unref(pkt.get());
            return ok && picture_from_avframe(s, std::move(f), out) ? finish(pts, dur, tb) : DecodeResult::Failed;
        }
        if (!s.is_wlc1) {
            avcodec_send_packet(s.dec_ctx, pkt.get());
            av_packet_unref(pkt.get());
            continue;
        }
        if (wlc1::is_packet(pkt->data, static_cast<size_t>(pkt->size))) {
            {
                std::lock_guard<std::mutex> q(s.spare_mtx);
                if (!s.spare_buffers.empty()) { out.bytes = std::move(s.spare_buffers.back()); s.spare_buffers.pop_back(); }
            }
            const bool ok = wlc1::unpack(pkt->data, static_cast<size_t>(pkt->size), out.wlc1, out.bytes, false);
            const int64_t pts = pkt->pts, dur = pkt->duration;
            av_packet_unref(pkt.get());
            if (!ok) return DecodeResult::Failed;
            out.width = static_cast<int>(out.wlc1.width);
            out.height = static_cast<int>(out.wlc1.height);
            out.is_wlc1_buffer = true;
            uint8_t* none[4] = {};
            const int stride[4] = {};
            if (!describe_planes(out, wlc1ff::to_av(out.wlc1), none, stride)) return DecodeResult::Failed;
            set_color(out, AVColorSpace(out.wlc1.matrix), AVColorRange(out.wlc1.range), AVChromaLocation(out.wlc1.chroma_location), out.wlc1.primaries, out.wlc1.transfer);
            return finish(pts, dur, tb);
        }
        wlc::FrameHeader h{};
        const bool ok = wlc::decode_frame_to_rgba(pkt->data, static_cast<size_t>(pkt->size), h, out.bytes);
        const int64_t pts = pkt->pts, dur = pkt->duration;
        av_packet_unref(pkt.get());
        if (!ok) return DecodeResult::Failed;
        out.width = static_cast<int>(h.width);
        out.height = static_cast<int>(h.height);
        uint8_t* data[4] = {out.bytes.data()};
        const int stride[4] = {out.width * 4};
        describe_planes(out, AV_PIX_FMT_RGBA, data, stride);
        out.has_alpha = (h.flags & wlc::FLAG_HAS_ALPHA) != 0;
        return finish(pts, dur, tb);
    }
}

// Flyttar läspositionen till bilden som visas vid 'sec' (eller närmaste nyckelbild före).
static void seek_file_locked(PlayerState& s, double sec) {
    if (s.is_wlc2_stream) {
        const auto& v = s.stream_video;
        const int64_t pts = static_cast<int64_t>(std::floor((sec + s.start_sec) * v.time_den / v.time_num + 1e-6));
        s.stream_packet_cursor = s.stream_reader.seek_pts(v.id, pts);
    } else if (s.fmt) {
        const AVStream* st = s.fmt->streams[s.video_stream_idx];
        av_seek_frame(s.fmt, s.video_stream_idx, static_cast<int64_t>((sec + s.start_sec) / av_q2d(st->time_base)), AVSEEK_FLAG_BACKWARD);
        if (s.dec_ctx) avcodec_flush_buffers(s.dec_ctx);
        s.draining = false;
    }
    s.decoded_until = sec;
}

static void decoder_worker_loop(PlayerState* state_ptr) {
    PlayerState& s = *state_ptr;
    bool rewound = false;
    while (!s.stop_decode_thread.load()) {
        bool room, ended;
        {
            std::lock_guard<std::mutex> q(s.queue_mtx);
            room = s.frame_queue.size() < PlayerState::MAX_QUEUED_FRAMES;
            ended = s.end_of_media;
        }
        if (!room || (ended && !s.loop_enabled)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            continue;
        }
        std::lock_guard<std::mutex> lock(s.media_mtx);
        DecodedVideoFrame frame;
        const DecodeResult r = decode_next_locked(s, frame);
        std::lock_guard<std::mutex> q(s.queue_mtx);
        if (r == DecodeResult::Ok) {
            frame.loop_start = rewound;
            rewound = false;
            s.end_of_media = false;
            s.frame_queue.push_back(std::move(frame));
        } else if (r == DecodeResult::End && s.loop_enabled && !rewound) {
            // Bildernas verkliga slut gäller om filhuvudet angav en annan längd.
            if (s.lap == 0 && std::fabs(s.decoded_until - s.lap_len) > 0.001) s.lap_len = s.decoded_until;
            ++s.lap;
            seek_file_locked(s, 0.0);
            rewound = true;
        } else if (r == DecodeResult::End) {
            s.end_of_media = true;
            if (rewound) break; // inget gick att avkoda efter återspolning
        }
        // Failed: hoppa över den skadade bilden och fortsätt.
    }
}

static void start_decoder_thread(PlayerState& s) {
    stop_decoder_thread(s);
    s.stop_decode_thread.store(false);
    s.decode_thread = std::thread(decoder_worker_loop, &s);
}

static GLuint compile_shader(GLenum kind, const char* source) {
    const GLuint sh = glCreateShader(kind);
    glShaderSource(sh, 1, &source, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(sh, sizeof log, nullptr, log);
        std::cerr << "Shader error: " << log << "\n";
    }
    return sh;
}

// Skickar WLC1-bufferten orörd till grafikkortet, som avkodar varje plan till en egen textur.
static void decode_wlc1_on_gpu(PlayerState& s, const DecodedVideoFrame& f) {
    if (!s.wlc1_prog) {
        const GLuint vs = compile_shader(GL_VERTEX_SHADER,
            "#version 150 core\n"
            "void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }\n");
        const GLuint fs = compile_shader(GL_FRAGMENT_SHADER, wlc1::FRAGMENT_SHADER);
        s.wlc1_prog = glCreateProgram();
        glAttachShader(s.wlc1_prog, vs);
        glAttachShader(s.wlc1_prog, fs);
        glLinkProgram(s.wlc1_prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        glGenVertexArrays(1, &s.wlc1_vao);
        glGenFramebuffers(1, &s.wlc1_fbo);
        glGenBuffers(3, s.wlc1_buf);
        glGenTextures(6, &s.wlc1_tex[0][0]);
    }
    wlc1::Plane planes[4];
    if (!wlc1::layout(f.wlc1, planes)) return;
    const unsigned turn = s.upload_turn++ % 3;
    const GLsizeiptr size = static_cast<GLsizeiptr>(f.bytes.size());
    glBindBuffer(GL_TEXTURE_BUFFER, s.wlc1_buf[turn]);
    glBufferData(GL_TEXTURE_BUFFER, size, f.bytes.data(), GL_STREAM_DRAW);

    glUseProgram(s.wlc1_prog);
    const GLenum formats[2] = {GL_RGBA32UI, GL_R32UI};
    const char* names[2] = {"uGroups", "uWords"};
    auto uniform = [&](const char* name) { return glGetUniformLocation(s.wlc1_prog, name); };
    for (int i = 0; i < 2; ++i) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(i));
        glBindTexture(GL_TEXTURE_BUFFER, s.wlc1_tex[turn][i]);
        glTexBuffer(GL_TEXTURE_BUFFER, formats[i], s.wlc1_buf[turn]);
        glUniform1i(uniform(names[i]), i);
    }
    glActiveTexture(GL_TEXTURE0);
    const int top = (1 << f.wlc1.depth) - 1;
    const bool wide = f.wlc1.depth > 8;
    glUniform1i(uniform("uSlopeScale"), f.wlc1.depth == 12 ? 4 : 1);
    glUniform1i(uniform("uTop"), top);
    glUniform1i(uniform("uWordCount"), static_cast<GLint>(size / 4));
    glUniform1f(uniform("uDivisor"), wide ? 65535.0f : 255.0f);
    glBindVertexArray(s.wlc1_vao);
    glBindFramebuffer(GL_FRAMEBUFFER, s.wlc1_fbo);
    glDisable(GL_BLEND);
    for (int i = 0; i < f.wlc1.planes; ++i) {
        const int w = static_cast<int>(planes[i].width), h = static_cast<int>(planes[i].height), internal = wide ? GL_R16 : GL_R8;
        if (!s.video_tex[i]) glGenTextures(1, &s.video_tex[i]);
        glBindTexture(GL_TEXTURE_2D, s.video_tex[i]);
        int* spec = s.video_tex_spec[i];
        if (spec[0] != w || spec[1] != h || spec[2] != internal) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, internal, w, h, 0, GL_RED, wide ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE, nullptr);
            spec[0] = w; spec[1] = h; spec[2] = internal;
        }
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.video_tex[i], 0);
        glViewport(0, 0, w, h);
        glUniform1i(uniform("uFirstGroup"), static_cast<GLint>(planes[i].first_group));
        glUniform1i(uniform("uGroupsX"), static_cast<GLint>(planes[i].groups_x));
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindBuffer(GL_TEXTURE_BUFFER, 0);
    glBindVertexArray(0);
}

static void upload_frame(PlayerState& s, DecodedVideoFrame& f) {
    if (f.is_wlc1_buffer) { decode_wlc1_on_gpu(s, f); return; }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    for (size_t i = 0; i < f.planes.size() && i < 4; ++i) {
        const PlaneView& p = f.planes[i];
        const bool wide = p.bytes_per_sample == 2;
        const GLenum layout = p.components == 4 ? GL_RGBA : p.components == 3 ? GL_RGB : GL_RED;
        const GLint internal = p.components == 4 ? GL_RGBA8 : p.components == 3 ? GL_RGB8 : wide ? GL_R16 : GL_R8;
        const GLenum type = wide ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
        if (!s.video_tex[i]) glGenTextures(1, &s.video_tex[i]);
        glBindTexture(GL_TEXTURE_2D, s.video_tex[i]);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, p.stride / (p.components * p.bytes_per_sample));
        int* spec = s.video_tex_spec[i];
        if (spec[0] != p.width || spec[1] != p.height || spec[2] != internal) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, internal, p.width, p.height, 0, layout, type, p.data);
            spec[0] = p.width; spec[1] = p.height; spec[2] = internal;
        } else {
            const GLsizeiptr size = static_cast<GLsizeiptr>(p.stride) * (p.height - 1) + static_cast<GLsizeiptr>(p.width) * p.components * p.bytes_per_sample;
            GLuint& buf = s.upload_buf[i][s.upload_turn % 3];
            if (!buf) glGenBuffers(1, &buf);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buf);
            glBufferData(GL_PIXEL_UNPACK_BUFFER, size, nullptr, GL_STREAM_DRAW);
            void* dst = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, size, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
            if (dst) std::memcpy(dst, p.data, static_cast<size_t>(size));
            const bool mapped = dst && glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            if (!mapped) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0); // reserv: ladda direkt från minnet
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, p.width, p.height, layout, type, mapped ? nullptr : p.data);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        }
    }
    ++s.upload_turn;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// Filens färgrymd som text till inforutan. Det som inte står i filen sägs inte stå där.
static std::string describe_color(const DecodedVideoFrame& f) {
    std::string out;
    switch (f.primaries) {
        case AVCOL_PRI_BT709:     out = "REC.709"; break;
        case AVCOL_PRI_BT2020:    out = "REC.2020"; break;
        case AVCOL_PRI_SMPTE432:  out = "DISPLAY P3"; break;
        case AVCOL_PRI_SMPTE431:  out = "DCI-P3"; break;
        case AVCOL_PRI_BT470BG:   out = "REC.601 PAL"; break;
        case AVCOL_PRI_SMPTE170M:
        case AVCOL_PRI_SMPTE240M: out = "REC.601 NTSC"; break;
        case AVCOL_PRI_SMPTE428:  out = "XYZ"; break;
        default: {
            const char* name = f.primaries == AVCOL_PRI_UNSPECIFIED ? nullptr : av_color_primaries_name(f.primaries);
            out = name && std::strcmp(name, "reserved") ? name : "NOT SET IN FILE";
        }
    }
    switch (f.transfer) {
        case AVCOL_TRC_SMPTE2084:    out += " PQ (HDR)"; break;
        case AVCOL_TRC_ARIB_STD_B67: out += " HLG (HDR)"; break;
        case AVCOL_TRC_IEC61966_2_1: out += " SRGB"; break;
        case AVCOL_TRC_LINEAR:       out += " LINEAR"; break;
        default: break;
    }
    if (!f.yuv_file) return out + "  RGB";
    const AVColorSpace m = f.matrix;
    out += std::string("  YUV ") + (m == AVCOL_SPC_BT709 ? "709" : m == AVCOL_SPC_BT2020_NCL ? "2020"
           : m == AVCOL_SPC_SMPTE170M || m == AVCOL_SPC_BT470BG ? "601" : m == AVCOL_SPC_SMPTE240M ? "240M" : m == AVCOL_SPC_FCC ? "FCC" : "709");
    if (f.stated_matrix == AVCOL_SPC_UNSPECIFIED || f.stated_matrix == AVCOL_SPC_RESERVED) out += " (GUESSED)";
    return out + (f.full_range ? "  FULL RANGE" : "  VIDEO RANGE");
}

static void present_frame(PlayerState& s, DecodedVideoFrame f) {
    upload_frame(s, f);
    s.info.width = f.width;
    s.info.height = f.height;
    s.info.has_alpha = f.has_alpha;
    s.info.color_space = describe_color(f);
    s.info.current_frame = static_cast<int64_t>(std::llround(f.pts * s.info.fps)) + 1;
    if (s.info.total_frames > 0) s.info.current_frame = std::min(s.info.current_frame, s.info.total_frames);
    if (s.is_wlc1) {
        s.info.bit_depth = f.depth;
        s.info.codec_label = f.is_wlc1_buffer ? "WLC1" : "WLC1 (OLD 8-BIT)";
    }
    if (f.is_wlc1_buffer) {
        std::lock_guard<std::mutex> q(s.spare_mtx);
        if (s.spare_buffers.size() < PlayerState::MAX_QUEUED_FRAMES + 2) s.spare_buffers.push_back(std::move(f.bytes));
    }
    f.bytes.clear();
    f.bytes.shrink_to_fit();
    f.av.reset();
    s.shown = std::move(f);
    s.has_picture = true;
}

static void sync_transport(PlayerState& s);

// Hoppar till en plats i klippet och visar den bilden direkt, även i pausläge.
static void seek_to(PlayerState& s, double sec) {
    if (!s.media_open) return;
    const double last_frame = s.info.duration_sec - 1.0 / std::max(1.0, s.info.fps);
    sec = std::clamp(sec, 0.0, std::max(0.0, last_frame));
    stop_decoder_thread(s);
    DecodedVideoFrame frame;
    bool got = false;
    {
        std::lock_guard<std::mutex> lock(s.media_mtx);
        std::lock_guard<std::mutex> q(s.queue_mtx);
        s.frame_queue.clear();
        s.end_of_media = false;
        s.lap = 0;
        s.finished = false;
        seek_file_locked(s, sec);
        // Formats med nyckelbilder (H.264): avkoda fram till exakt rätt bild.
        DecodedVideoFrame f;
        while (decode_next_locked(s, f) == DecodeResult::Ok) {
            frame = std::move(f);
            got = true;
            if (frame.pts + frame.duration > sec + 1e-6) break;
        }
    }
    if (got) {
        sec = std::max(0.0, frame.pts);
        present_frame(s, std::move(frame));
    }
    s.presented_frame_times.clear();
    s.audio.seek(sec);
    s.cued = false;
    sync_transport(s); // stanna klockan tills kön är fylld igen
    start_decoder_thread(s);
}

// Startar och stoppar klocka + ljud tillsammans.
static void sync_transport(PlayerState& s) {
    if (s.media_open && !s.cued) {
        std::lock_guard<std::mutex> q(s.queue_mtx);
        s.cued = s.end_of_media || s.frame_queue.size() >= PlayerState::MAX_QUEUED_FRAMES - 2;
    }
    const bool run = s.media_open && s.is_playing && !s.dragging_scrubber && s.cued;
    if (run == s.audio_running) return;
    if (run) s.audio.play(); else s.audio.pause();
    s.audio_running = run;
}

static void toggle_play(PlayerState& s) {
    if (!s.is_playing) {
        if (s.finished) seek_to(s, 0.0);
    }
    s.is_playing = !s.is_playing;
}

static void sync_audio_selection(PlayerState& s) {
    for (size_t i = 0; i < s.audio_tracks.size(); ++i) s.audio.select(i, s.audio_tracks[i].selected);
    refresh_active_audio_sample_rate(s);
}

// Visar den bild som ljudklockan säger ska synas nu. Returnerar true om bilden byttes.
static bool update_playback(PlayerState& s) {
    if (!s.audio_running) return false;
    s.audio.set_loop(s.loop_enabled, s.lap_len);
    const double t = s.audio.clock();
    DecodedVideoFrame next;
    bool got = false, finished = false;
    {
        std::lock_guard<std::mutex> q(s.queue_mtx);
        while (!s.frame_queue.empty()) {
            DecodedVideoFrame& f = s.frame_queue.front();
            if (f.at > t + 0.004) break;
            if (f.loop_start && !s.loop_enabled) { finished = !got; break; }
            if (got) ++s.dropped;
            next = std::move(f);
            s.frame_queue.pop_front();
            got = true;
        }
        if (s.frame_queue.empty() && s.end_of_media && !got && t >= s.shown.at + s.shown.duration) finished = true;
        if (finished) { s.frame_queue.clear(); s.end_of_media = true; }
    }
    if (finished) {
        s.finished = true;
        s.is_playing = false;
    }
    if (!got) return false;
    s.worst_sync = std::max(s.worst_sync, std::fabs(t - next.at));
    present_frame(s, std::move(next));
    record_presented_frame(s);
    ++s.presented;
    return true;
}

static bool open_wlc2(PlayerState& s, const std::string& path, std::string& error) {
    if (!s.stream_reader.open(path, error)) return false;
    const wlc2fmt::Stream* video = nullptr;
    for (const auto& st : s.stream_reader.streams()) if (st.kind == wlc2fmt::Kind::Video) { video = &st; break; }
    if (!video) { error = "No video stream"; return false; }
    s.stream_video = *video;
    s.is_wlc2_stream = true;

    // Bildfrekvens och gemensam nollpunkt ur de verkliga tidsstämplarna.
    std::vector<int64_t> delta;
    int64_t prev = AV_NOPTS_VALUE, last = 0;
    double start = 1e30;
    for (const auto& st : s.stream_reader.streams())
        for (const auto& ix : s.stream_reader.index())
            if (ix.stream_id == st.id) { start = std::min(start, double(ix.pts) * st.time_num / st.time_den); break; }
    for (const auto& ix : s.stream_reader.index()) {
        if (ix.stream_id != video->id) continue;
        ++s.info.total_frames;
        if (prev != AV_NOPTS_VALUE && ix.pts > prev) delta.push_back(ix.pts - prev);
        prev = last = ix.pts;
    }
    if (!s.info.total_frames) { error = "No video frames"; return false; }
    s.start_sec = start;
    const double tick = double(video->time_num) / video->time_den;
    double step = 1.0 / 30.0;
    if (!delta.empty()) {
        std::nth_element(delta.begin(), delta.begin() + delta.size() / 2, delta.end());
        step = double(delta[delta.size() / 2]) * tick;
    }
    s.info.fps = std::clamp(1.0 / step, 1.0, 1000.0);
    s.info.duration_sec = double(last) * tick - start + step;
    s.info.codec_label = video->profile == wlc2fmt::Profile::Performance ? "WLC2 PERFORMANCE" : "WLC2";
    s.info.bit_depth = wlc2ff::bit_depth(video->pixel);
    return true;
}

static bool open_ffmpeg(PlayerState& s, const std::string& path, std::string& error) {
    if (avformat_open_input(&s.fmt, path.c_str(), nullptr, nullptr) < 0) { error = "Could not open file"; return false; }
    const int prev_log = av_log_get_level();
    av_log_set_level(AV_LOG_QUIET);
    avformat_find_stream_info(s.fmt, nullptr);
    av_log_set_level(prev_log);
    for (unsigned int i = 0; i < s.fmt->nb_streams; ++i) {
        AVStream* st = s.fmt->streams[i];
        const bool wlc1 = st->codecpar->codec_tag == wlc::FOURCC_WLC1;
        if (s.video_stream_idx < 0 && (wlc1 || st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            s.video_stream_idx = static_cast<int>(i);
            s.is_wlc1 = wlc1;
        } else {
            st->discard = AVDISCARD_ALL; // ljudet läses av ljudmotorn
        }
    }
    if (s.video_stream_idx < 0) { error = "No video stream found"; return false; }
    AVStream* st = s.fmt->streams[s.video_stream_idx];
    if (s.fmt->start_time != AV_NOPTS_VALUE) s.start_sec = double(s.fmt->start_time) / AV_TIME_BASE;
    const AVRational fr = st->avg_frame_rate.num > 0 ? st->avg_frame_rate : st->r_frame_rate;
    s.info.fps = fr.num > 0 && fr.den > 0 ? av_q2d(fr) : 30.0;
    s.info.total_frames = st->nb_frames;
    // Videons längd styr, så att en längre ljudsvans inte ger ett hål när klippet loopar.
    if (st->duration > 0) s.info.duration_sec = double(st->duration) * av_q2d(st->time_base);
    else if (s.fmt->duration > 0) s.info.duration_sec = double(s.fmt->duration) / AV_TIME_BASE;
    if (s.info.total_frames <= 0) s.info.total_frames = std::llround(s.info.duration_sec * s.info.fps);
    s.info.codec_label = detect_codec_label(st->codecpar, s.is_wlc1);
    s.info.bit_depth = 8;
    if (s.is_wlc1) return true;
    if (st->codecpar->codec_id == AV_CODEC_ID_NOTCHLC) {
        s.is_notchlc = true;
        s.info.codec_label = "NotchLC";
        s.info.bit_depth = 12;
        return true;
    }

    const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!dec) { error = "No decoder for this video codec"; return false; }
    s.dec_ctx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(s.dec_ctx, st->codecpar);
    s.dec_ctx->pkt_timebase = st->time_base;
    s.dec_ctx->thread_count = 0;
    if (avcodec_open2(s.dec_ctx, dec, nullptr) < 0) { error = "Could not open decoder"; return false; }
    s.info.bit_depth = detect_bit_depth(s.dec_ctx->pix_fmt, false);
    return true;
}

static bool open_media(PlayerState& s, const std::string& path) {
    close_media(s);
    char signature[8]{};
    {
        std::ifstream probe(path, std::ios::binary);
        probe.read(signature, 8);
    }
    std::string error;
    bool ok;
    if (!std::memcmp(signature, "WLC2EXP1", 8)) {
        error = "Old experimental WLC2 file. Re-export it with WLC Batch Transcoder.";
        ok = false;
    } else if (!std::memcmp(signature, "WLC2FMT2", 8)) {
        ok = open_wlc2(s, path, error);
    } else {
        ok = open_ffmpeg(s, path, error);
    }
    DecodedVideoFrame first;
    if (ok && decode_next_locked(s, first) != DecodeResult::Ok) { error = "No video frame could be decoded"; ok = false; }
    if (!ok) {
        std::cerr << "WLC Player: " << path << ": " << error << "\n";
        close_media(s);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "WLC Player", (fs::path(path).filename().string() + "\n\n" + error).c_str(), SDL_GL_GetCurrentWindow());
        return false;
    }
    s.info.file_path = path;
    s.info.filename = fs::path(path).filename().string();
    std::error_code ec;
    s.info.file_size_bytes = static_cast<uint64_t>(fs::file_size(path, ec));

    std::string audio_error;
    s.audio.open(path, s.is_wlc2_stream, s.start_sec, audio_error);
    if (!audio_error.empty()) std::cerr << "WLC Player: " << audio_error << "\n";
    for (const auto& t : s.audio.tracks()) {
        AudioStreamItem item;
        item.track_number = static_cast<int>(s.audio_tracks.size()) + 1;
        item.sample_rate = t.sample_rate;
        item.label = t.label;
        item.selected = item.track_number <= 2;
        s.audio_tracks.push_back(std::move(item));
    }
    s.media_open = true;
    s.is_playing = true;
    s.lap_len = s.info.duration_sec;
    s.presented = s.dropped = 0;
    s.worst_sync = s.worst_gap = 0;
    sync_audio_selection(s);
    present_frame(s, std::move(first));     // här blir storleken känd
    crashlog::info("Opened " + path + " (" + s.info.codec_label + ", " + std::to_string(s.info.width) + "x" + std::to_string(s.info.height) + ", " + format_1_decimal(s.info.fps) + " fps, " + std::to_string(s.info.bit_depth) + " bit)");
    start_decoder_thread(s);
    return true;
}

// ---------- fjärrstyrning från Bitfocus Companion ----------
static bool sound_is_off(const PlayerState& s) {
    return !s.audio_tracks.empty() && std::none_of(s.audio_tracks.begin(), s.audio_tracks.end(), [](const AudioStreamItem& t) { return t.selected; });
}

static nlohmann::json remote_state(const PlayerState& s) {
    nlohmann::json tracks = nlohmann::json::array();
    for (const auto& t : s.audio_tracks) tracks.push_back({{"name", t.label}, {"on", t.selected}});
    nlohmann::json j = {{"file", s.media_open ? s.info.filename : ""}, {"playing", s.media_open && s.is_playing}, {"loop", s.loop_enabled.load()}, {"tracks", tracks}, {"muted", sound_is_off(s)}};
    if (!s.media_open) return j;
    // Hela sekunder och procent, så att inget skickas när ingen knapp skulle ändras.
    const double at = std::clamp(s.shown.pts, 0.0, s.info.duration_sec);
    j["time"] = int64_t(at);
    j["left"] = int64_t(std::ceil(s.info.duration_sec - at));
    j["length"] = int64_t(std::llround(s.info.duration_sec));
    j["progress"] = s.info.duration_sec > 0 ? int(100.0 * at / s.info.duration_sec) : 0;
    j["codec"] = s.info.codec_label;
    j["width"] = s.info.width;
    j["height"] = s.info.height;
    j["fps"] = std::round(s.info.fps * 100.0) / 100.0;
    j["dropped"] = s.dropped;
    return j;
}

static void run_command(PlayerState& s, std::vector<bool>& before_mute, const std::string& cmd, const nlohmann::json& a) {
    if (cmd == "loop") { s.loop_enabled = control::on_off(a, s.loop_enabled); return; }
    if (cmd != "play" && cmd != "restart" && cmd != "seek" && cmd != "skip" && cmd != "track" && cmd != "mute") throw std::runtime_error("Unknown command: " + cmd);
    if (!s.media_open) throw std::runtime_error("No clip is open");
    if (cmd == "play") {
        if (control::on_off(a, s.is_playing) != s.is_playing) toggle_play(s);
    } else if (cmd == "restart") {
        seek_to(s, 0.0);
        s.is_playing = true;
    } else if (cmd == "seek") {
        const double t = control::number(a, "time");
        if (t < 0 || t > s.info.duration_sec) throw std::runtime_error("The clip is not that long");
        seek_to(s, t);
    } else if (cmd == "skip") {
        seek_to(s, s.shown.pts + control::number(a, "by"));
    } else if (cmd == "track") {
        const double n = control::number(a, "track");
        if (n < 1 || n > double(s.audio_tracks.size()) || n != std::floor(n)) throw std::runtime_error("There is no such audio track");
        AudioStreamItem& t = s.audio_tracks[size_t(n) - 1];
        t.selected = control::on_off(a, t.selected);
        sync_audio_selection(s);
    } else if (cmd == "mute") {
        if (s.audio_tracks.empty()) throw std::runtime_error("The clip has no sound");
        const bool now = sound_is_off(s), want = control::on_off(a, now);
        if (want == now) return;
        if (want) {
            before_mute.clear();
            for (auto& t : s.audio_tracks) { before_mute.push_back(t.selected); t.selected = false; }
        } else {
            // Samma spår som innan. Annars spår 1 och 2, som när ett klipp öppnas.
            const bool known = before_mute.size() == s.audio_tracks.size();
            for (size_t i = 0; i < s.audio_tracks.size(); ++i) s.audio_tracks[i].selected = known ? before_mute[i] : i < 2;
        }
        sync_audio_selection(s);
    }
}

constexpr float CHAR_W = 12.0f; // ett tecken i gränssnittets text

static std::string audio_menu_label(const PlayerState& s) {
    const auto on = std::count_if(s.audio_tracks.begin(), s.audio_tracks.end(), [](const auto& t) { return t.selected; });
    return "AUDIO TRACKS (" + std::to_string(on) + "/" + std::to_string(s.audio_tracks.size()) + ")";
}

struct UILayout {
    RectF menu_bar;
    RectF audio_menu_btn;
    RectF scrubber_track;
    RectF btn_play_pause;
    RectF btn_loop;
    RectF btn_inspect;
    RectF btn_companion;
    RectF btn_log;
    RectF last_time;        // "stängdes oväntat förra gången", tom annars
    RectF last_time_close;
    std::vector<RectF> audio_item_rects;
    RectF preset_12_rect;
    RectF preset_all_rect;
    RectF preset_mute_rect;
};

static UILayout compute_ui_layout(const PlayerState& s, int win_w, int win_h) {
    UILayout ui{};
    float w = static_cast<float>(std::max(1, win_w));
    float h = static_cast<float>(std::max(1, win_h));

    ui.menu_bar = { 0.0f, 0.0f, w, 28.0f };
    ui.audio_menu_btn = { 10.0f, 3.0f, static_cast<float>(audio_menu_label(s).size()) * CHAR_W + 14.0f, 22.0f };

    float bottom_panel_h = 82.0f;
    float panel_y = h - bottom_panel_h;

    ui.scrubber_track = { 24.0f, panel_y + 12.0f, std::max(60.0f, w - 48.0f), 12.0f };

    float btn_y = panel_y + 34.0f;
    float btn_h = 34.0f;
    ui.btn_play_pause = { 24.0f, btn_y, 110.0f, btn_h };
    ui.btn_loop       = { 144.0f, btn_y, 100.0f, btn_h };
    ui.btn_inspect    = { 254.0f, btn_y, 115.0f, btn_h };
    ui.btn_companion  = { 379.0f, btn_y, 310.0f, btn_h };
    ui.btn_log        = { 699.0f, btn_y, 60.0f, btn_h };
    if (!crashlog::last_time().empty()) {
        ui.last_time       = { 24.0f, panel_y - 38.0f, 58 * CHAR_W + 20.0f, 28.0f };
        ui.last_time_close = { ui.last_time.x + ui.last_time.w + 4.0f, ui.last_time.y, 28.0f, 28.0f };
    }

    if (s.audio_menu_open) {
        float item_h = 24.0f;
        float item_w = 260.0f;
        for (const auto& t : s.audio_tracks) item_w = std::max(item_w, static_cast<float>(t.label.size() + 4) * CHAR_W + 10.0f);
        float start_y = ui.menu_bar.y + ui.menu_bar.h + 2.0f;
        for (size_t i = 0; i < s.audio_tracks.size(); ++i) {
            ui.audio_item_rects.push_back({ 10.0f, start_y + i * item_h, item_w, item_h - 2.0f });
        }
        float p_y = start_y + s.audio_tracks.size() * item_h + 4.0f;
        ui.preset_12_rect   = { 10.0f, p_y, item_w, item_h - 2.0f };
        ui.preset_all_rect  = { 10.0f, p_y + item_h, item_w, item_h - 2.0f };
        ui.preset_mute_rect = { 10.0f, p_y + item_h * 2.0f, item_w, item_h - 2.0f };
    }

    return ui;
}

struct BatchVertex {
    float x, y, u, v, r, g, b, a;
};

static void append_quad_px(
    std::vector<BatchVertex>& verts,
    int draw_w, int draw_h,
    float px_x, float px_y, float px_w, float px_h,
    float u0, float v0, float u1, float v1,
    float r, float g, float b, float a
) {
    float x0 = (px_x / static_cast<float>(draw_w)) * 2.0f - 1.0f;
    float x1 = ((px_x + px_w) / static_cast<float>(draw_w)) * 2.0f - 1.0f;
    float y1 = 1.0f - (px_y / static_cast<float>(draw_h)) * 2.0f;
    float y0 = 1.0f - ((px_y + px_h) / static_cast<float>(draw_h)) * 2.0f;

    verts.push_back({x0, y0, u0, v1, r, g, b, a});
    verts.push_back({x1, y0, u1, v1, r, g, b, a});
    verts.push_back({x1, y1, u1, v0, r, g, b, a});
    verts.push_back({x0, y0, u0, v1, r, g, b, a});
    verts.push_back({x1, y1, u1, v0, r, g, b, a});
    verts.push_back({x0, y1, u0, v0, r, g, b, a});
}

static void append_checkerboard_px(
    std::vector<BatchVertex>& verts,
    int draw_w, int draw_h,
    float px_x, float px_y, float px_w, float px_h,
    float cell_px
) {
    if (px_w <= 0.0f || px_h <= 0.0f || cell_px <= 1.0f) return;

    int cols = static_cast<int>(std::ceil(px_w / cell_px));
    int rows = static_cast<int>(std::ceil(px_h / cell_px));

    for (int r = 0; r < rows; ++r) {
        float cy = px_y + static_cast<float>(r) * cell_px;
        float ch = std::min(cell_px, (px_y + px_h) - cy);
        if (ch <= 0.0f) continue;

        for (int c = 0; c < cols; ++c) {
            float cx = px_x + static_cast<float>(c) * cell_px;
            float cw = std::min(cell_px, (px_x + px_w) - cx);
            if (cw <= 0.0f) continue;

            bool light = ((r + c) % 2) == 0;
            float shade = light ? 0.78f : 0.56f;
            append_quad_px(verts, draw_w, draw_h, cx, cy, cw, ch, 0.0f, 0.0f, 1.0f, 1.0f, shade, shade, shade, 1.0f);
        }
    }
}

static void append_text_px(
    std::vector<BatchVertex>& verts,
    int draw_w, int draw_h,
    float sx, float sy,
    const std::string& text,
    float left_x, float top_y, float pixel_size,
    bool centered,
    float r, float g, float b, float a
) {
    float adv_x = 6.0f * pixel_size;
    float total_w = static_cast<float>(text.size()) * adv_x;
    float cur_x = centered ? (left_x - total_w * 0.5f) : left_x;

    for (char c : text) {
        const uint8_t* glyph = glyph_5x7(c);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (glyph[row] & (1 << (4 - col))) {
                    append_quad_px(
                        verts, draw_w, draw_h,
                        (cur_x + col * pixel_size) * sx,
                        (top_y + row * pixel_size) * sy,
                        pixel_size * sx, pixel_size * sy,
                        0.0f, 0.0f, 1.0f, 1.0f,
                        r, g, b, a
                    );
                }
            }
        }
        cur_x += adv_x;
    }
}

static void render_scene(SDL_Window* window, PlayerState& s, const DeepScreen& screen, const control::Remote& remote, const UILayout& ui, bool controls_visible) {
    int win_w = 0, win_h = 0, draw_w = 0, draw_h = 0;
    SDL_GetWindowSize(window, &win_w, &win_h);
    SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);

    glViewport(0, 0, draw_w, draw_h);
    glClearColor(0.06f, 0.07f, 0.08f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (draw_w <= 0 || draw_h <= 0 || win_w <= 0 || win_h <= 0) return;

    float sx = static_cast<float>(draw_w) / static_cast<float>(win_w);
    float sy = static_cast<float>(draw_h) / static_cast<float>(win_h);

    const char* vs_src =
        "#version 150 core\n"
        "in vec2 aPos;\n"
        "in vec2 aTex;\n"
        "in vec4 aCol;\n"
        "out vec2 vTex;\n"
        "out vec4 vCol;\n"
        "void main() {\n"
        "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
        "  vTex = aTex;\n"
        "  vCol = aCol;\n"
        "}\n";

    const char* fs_src =
        "#version 150 core\n"
        "in vec2 vTex;\n"
        "in vec4 vCol;\n"
        "out vec4 FragColor;\n"
        "uniform sampler2D uTex, uTex1, uTex2, uTex3;\n"
        "uniform int uMode;\n"        // 0 = RGBA, 1 = YUV, 2 = GBR
        "uniform bool uAlpha;\n"
        "uniform float uScale;\n"     // texturvärde -> 0..1 av formatets bitdjup
        "uniform float uChromaShift;\n"
        "uniform vec4 uRange;\n"      // luma offset/skala, kroma offset/skala
        "uniform vec2 uK;\n"          // Kr, Kb
        "void main() {\n"
        "  vec4 c = texture(uTex, vTex);\n"
        "  if (uMode != 0) {\n"
        "    vec2 ct = vTex + vec2(uChromaShift, 0.0);\n"
        "    vec3 p = vec3(c.r, texture(uTex1, ct).r, texture(uTex2, ct).r) * uScale;\n"
        "    c.a = uAlpha ? texture(uTex3, vTex).r * uScale : 1.0;\n"
        "    if (uMode == 2) c.rgb = p.zxy;\n"
        "    else {\n"
        "      float y = (p.x - uRange.x) * uRange.y;\n"
        "      vec2 uv = (p.yz - uRange.z) * uRange.w;\n"
        "      float r = y + 2.0 * (1.0 - uK.x) * uv.y;\n"
        "      float b = y + 2.0 * (1.0 - uK.y) * uv.x;\n"
        "      c.rgb = vec3(r, (y - uK.x * r - uK.y * b) / (1.0 - uK.x - uK.y), b);\n"
        "    }\n"
        "  } else if (!uAlpha) c.a = 1.0;\n"
        "  FragColor = clamp(c, 0.0, 1.0) * vCol;\n"
        "}\n";

    static GLuint prog = 0, vao = 0, vbo = 0, white_tex = 0;
    if (prog == 0) {
        GLuint vs = glCreateShader(GL_VERTEX_SHADER);
        glShaderSource(vs, 1, &vs_src, nullptr);
        glCompileShader(vs);

        GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
        glShaderSource(fs, 1, &fs_src, nullptr);
        glCompileShader(fs);

        prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);

        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);

        GLint pos_loc = glGetAttribLocation(prog, "aPos");
        GLint tex_loc = glGetAttribLocation(prog, "aTex");
        GLint col_loc = glGetAttribLocation(prog, "aCol");
        glEnableVertexAttribArray(pos_loc);
        glVertexAttribPointer(pos_loc, 2, GL_FLOAT, GL_FALSE, sizeof(BatchVertex), (void*)offsetof(BatchVertex, x));
        glEnableVertexAttribArray(tex_loc);
        glVertexAttribPointer(tex_loc, 2, GL_FLOAT, GL_FALSE, sizeof(BatchVertex), (void*)offsetof(BatchVertex, u));
        glEnableVertexAttribArray(col_loc);
        glVertexAttribPointer(col_loc, 4, GL_FLOAT, GL_FALSE, sizeof(BatchVertex), (void*)offsetof(BatchVertex, r));

        uint8_t white_px[4] = { 255, 255, 255, 255 };
        glGenTextures(1, &white_tex);
        glBindTexture(GL_TEXTURE_2D, white_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white_px);
    }

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(prog);
    auto uniform = [&](const char* name) { return glGetUniformLocation(prog, name); };
    auto bind_unit = [](size_t unit, GLuint tex) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, tex);
        glActiveTexture(GL_TEXTURE0);
    };
    for (size_t i = 1; i < 4; ++i) bind_unit(i, white_tex);
    glUniform1i(uniform("uTex"), 0);
    glUniform1i(uniform("uTex1"), 1);
    glUniform1i(uniform("uTex2"), 2);
    glUniform1i(uniform("uTex3"), 3);
    glUniform1i(uniform("uMode"), 0);
    glUniform1i(uniform("uAlpha"), 1);
    glBindVertexArray(vao);

    auto flush_batch = [&](GLuint tex, std::vector<BatchVertex>& batch) {
        if (batch.empty()) return;
        glBindTexture(GL_TEXTURE_2D, tex);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, batch.size() * sizeof(BatchVertex), batch.data(), GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(batch.size()));
        batch.clear();
    };

    static std::vector<BatchVertex> batch;
    batch.clear();

    if (s.has_picture) {
        float video_aspect = static_cast<float>(s.shown.width) / static_cast<float>(s.shown.height);
        float win_aspect = static_cast<float>(draw_w) / static_cast<float>(draw_h);
        float quad_w = static_cast<float>(draw_w);
        float quad_h = static_cast<float>(draw_h);
        if (win_aspect > video_aspect) {
            quad_w = quad_h * video_aspect;
        } else {
            quad_h = quad_w / video_aspect;
        }
        float px_x = (static_cast<float>(draw_w) - quad_w) * 0.5f;
        float px_y = (static_cast<float>(draw_h) - quad_h) * 0.5f;

        if (s.info.has_alpha) {
            float cell_px = std::max(8.0f, 12.0f * sx);
            append_checkerboard_px(batch, draw_w, draw_h, px_x, px_y, quad_w, quad_h, cell_px);
            flush_batch(white_tex, batch);
        }

        append_quad_px(batch, draw_w, draw_h, px_x, px_y, quad_w, quad_h, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f);
        const DecodedVideoFrame& f = s.shown;
        const float max_code = static_cast<float>((1 << f.depth) - 1), step = static_cast<float>(1 << (f.depth - 8));
        glUniform1i(uniform("uMode"), f.kind == PictureKind::YUV ? 1 : f.kind == PictureKind::GBR ? 2 : 0);
        glUniform1i(uniform("uAlpha"), f.has_alpha);
        glUniform1f(uniform("uScale"), f.depth > 8 ? 65535.0f / max_code : 1.0f);
        glUniform1f(uniform("uChromaShift"), f.chroma_left ? 0.5f / static_cast<float>(f.width) : 0.0f);
        if (f.full_range) glUniform4f(uniform("uRange"), 0.0f, 1.0f, 128.0f * step / max_code, 1.0f);
        else glUniform4f(uniform("uRange"), 16.0f * step / max_code, max_code / (219.0f * step), 128.0f * step / max_code, max_code / (224.0f * step));
        float kr = 0.2126f, kb = 0.0722f;
        switch (f.matrix) {
            case AVCOL_SPC_SMPTE170M:
            case AVCOL_SPC_BT470BG:    kr = 0.299f;  kb = 0.114f;  break;
            case AVCOL_SPC_FCC:        kr = 0.30f;   kb = 0.11f;   break;
            case AVCOL_SPC_SMPTE240M:  kr = 0.212f;  kb = 0.087f;  break;
            case AVCOL_SPC_BT2020_NCL: kr = 0.2627f; kb = 0.0593f; break;
            default: break;
        }
        glUniform2f(uniform("uK"), kr, kb);
        for (size_t i = 1; i < 4; ++i) bind_unit(i, i < f.planes.size() ? s.video_tex[i] : white_tex);
        flush_batch(s.video_tex[0], batch);
        glUniform1i(uniform("uMode"), 0);
        glUniform1i(uniform("uAlpha"), 1);
    } else if (s.logo.id != 0 && s.logo.width > 0 && s.logo.height > 0) {
        float aspect = static_cast<float>(s.logo.width) / static_cast<float>(s.logo.height);
        float max_w = static_cast<float>(draw_w) * 0.42f;
        float max_h = static_cast<float>(draw_h) * 0.42f;
        float lw = max_w;
        float lh = lw / aspect;
        if (lh > max_h) {
            lh = max_h;
            lw = lh * aspect;
        }
        float lx = (static_cast<float>(draw_w) - lw) * 0.5f;
        float ly = (static_cast<float>(draw_h) - lh) * 0.34f;
        append_quad_px(batch, draw_w, draw_h, lx, ly, lw, lh, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f);
        flush_batch(s.logo.id, batch);
    }

    if (!s.has_picture) {
        float scale = std::max(2.0f, static_cast<float>(win_h) / 220.0f);
        float text_y = static_cast<float>(win_h) * 0.66f;
        append_text_px(batch, draw_w, draw_h, sx, sy, "DRAG AND DROP FILE",
                       static_cast<float>(win_w) * 0.5f, text_y, scale, true, 0.94f, 0.96f, 0.98f, 1.0f);
    }

    if (s.inspector_open) {
        const double current_disk_mb = s.disk_mb_per_sec;

        bool keeping_up = (!s.is_playing) || (s.info.actual_fps >= s.info.fps * 0.96);

        // Ett namn som inte får plats i fönstret kortas i mitten, så att rutan alltid täcker texten.
        const size_t room = static_cast<size_t>(std::max(20.0f, (static_cast<float>(win_w) - 72.0f) / CHAR_W));
        std::string f_line   = "FILE: " + (s.info.filename.empty() ? "NONE" : ui_text(s.info.filename));
        if (f_line.size() > room) f_line = f_line.substr(0, room / 2 - 2) + "..." + f_line.substr(f_line.size() - (room - room / 2 - 1));
        std::string s_line   = "SIZE ON DISK: " + (s.info.file_size_bytes > 0 ? format_file_size(s.info.file_size_bytes) : "0.0 MB");
        std::string c_line   = "CODEC: " + s.info.codec_label + "  FILE DEPTH: " + std::to_string(s.info.bit_depth) + " BIT";
        std::string a_line   = std::string("ALPHA: ") + (s.info.has_alpha ? "YES" : "NO") +
                               "  SAMPLE RATE: " + (s.info.audio_sample_rate_hz > 0 ? (std::to_string(s.info.audio_sample_rate_hz) + " HZ") : "NONE");
        std::string r_line   = "RES: " + std::to_string(s.info.width) + "X" + std::to_string(s.info.height);
        std::string fps_line = "FPS: " + format_1_decimal(s.info.actual_fps) + " / " + format_1_decimal(s.info.fps) +
                               (keeping_up ? " (OK)" : " (DROP)");
        std::string p_line   = "FRAME: " + std::to_string(s.info.current_frame) +
                               (s.info.total_frames > 0 ? ("/" + std::to_string(s.info.total_frames)) : "");
        std::string d_line   = "DISK READ: " + format_1_decimal(current_disk_mb) + " MB/S";
        std::string st_line  = std::string("STATE: ") + (s.is_playing ? "PLAY" : "PAUSED") +
                               "  LOOP: " + (s.loop_enabled ? "ON" : "OFF");
        std::string co_line  = "COMPANION: " + remote.status();
        // Ytan kan ha fler bitar än skärmen, och då är det skärmen som avgör.
        const int shown_bits = std::min(screen.surface_bits(), screen.display_bits() ? screen.display_bits() : 16);
        std::string cs_line  = "COLOR SPACE: " + (s.has_picture ? s.info.color_space : "NONE");
        std::string sc_line  = "WINDOW: " + (screen.surface_bits() > 10 ? std::string("16 BIT FLOAT") : std::to_string(screen.surface_bits()) + " BIT") +
                               (screen.display_bits() ? "  DISPLAY: " + std::to_string(screen.display_bits()) + " BIT" : "");

        struct Line { const std::string& text; float r, g, b; };
        const Line list[] = {
            {f_line, 0.95f, 0.96f, 0.98f}, {s_line, 0.95f, 0.96f, 0.98f}, {c_line, 0.95f, 0.96f, 0.98f}, {cs_line, 0.95f, 0.96f, 0.98f},
            {sc_line, shown_bits < s.info.bit_depth ? 0.98f : 0.95f, shown_bits < s.info.bit_depth ? 0.75f : 0.96f, shown_bits < s.info.bit_depth ? 0.35f : 0.98f},
            {a_line, 0.95f, 0.96f, 0.98f}, {r_line, 0.95f, 0.96f, 0.98f},
            {fps_line, keeping_up ? 0.35f : 0.98f, keeping_up ? 0.90f : 0.42f, keeping_up ? 0.55f : 0.35f},
            {p_line, 0.95f, 0.96f, 0.98f}, {d_line, 0.45f, 0.85f, 1.0f}, {st_line, 0.95f, 0.96f, 0.98f}, {co_line, 0.95f, 0.96f, 0.98f},
        };
        size_t max_chars = 0;
        for (const Line& l : list) max_chars = std::max(max_chars, l.text.size());
        const float text_h = static_cast<float>(std::size(list)) * 18.0f;
        const float box_w = std::max(560.0f, static_cast<float>(max_chars) * CHAR_W + 32.0f);
        const float box_h = text_h + 186.0f;
        const float box_x = 20.0f;
        const float box_y = 42.0f;

        append_quad_px(batch, draw_w, draw_h, box_x * sx, box_y * sy, box_w * sx, box_h * sy,
                       0, 0, 1, 1, 0.18f, 0.19f, 0.21f, 0.88f);
        float line_y = box_y + 12.0f;
        for (const Line& l : list) {
            append_text_px(batch, draw_w, draw_h, sx, sy, l.text, box_x + 16.0f, line_y, 2.0f, false, l.r, l.g, l.b, 1.0f);
            line_y += 18.0f;
        }

        const std::vector<float> wave_copy = s.audio.waveform();
        bool any_audio_selected = false;
        for (const auto& tr : s.audio_tracks) {
            if (tr.selected) { any_audio_selected = true; break; }
        }

        float wx = box_x + 16.0f;
        float wy = box_y + text_h + 18.0f;
        float ww = box_w - 32.0f;
        float wh = 150.0f;
        append_quad_px(batch, draw_w, draw_h, wx * sx, wy * sy, ww * sx, wh * sy,
                       0, 0, 1, 1, 0.10f, 0.11f, 0.13f, 0.90f);

        if (any_audio_selected && !wave_copy.empty()) {
            size_t n = wave_copy.size();
            float bar_w = std::max(2.0f, ww / static_cast<float>(n));
            float mid_y = wy + wh * 0.5f;
            for (size_t i = 0; i < n; ++i) {
                float amp = std::min(1.0f, std::fabs(wave_copy[i]) * 2.5f);
                float bh = std::max(2.0f, amp * (wh * 0.45f));
                float bx = wx + static_cast<float>(i) * (ww / static_cast<float>(n));
                append_quad_px(batch, draw_w, draw_h,
                               bx * sx, (mid_y - bh) * sy,
                               std::max(1.5f, bar_w - 1.0f) * sx, (bh * 2.0f) * sy,
                               0, 0, 1, 1, 0.27f, 0.82f, 0.51f, 0.95f);
            }
        } else {
            append_text_px(batch, draw_w, draw_h, sx, sy, "NO ACTIVE AUDIO WAVE",
                           wx + ww * 0.5f, wy + wh * 0.5f - 7.0f, 2.0f, true, 0.63f, 0.66f, 0.71f, 0.90f);
        }
    }

    if (controls_visible) {
        append_quad_px(batch, draw_w, draw_h, ui.menu_bar.x * sx, ui.menu_bar.y * sy, ui.menu_bar.w * sx, ui.menu_bar.h * sy,
                       0, 0, 1, 1, 0.13f, 0.14f, 0.16f, 0.92f);

        const std::string menu_label = audio_menu_label(s);
        append_quad_px(batch, draw_w, draw_h,
                       ui.audio_menu_btn.x * sx, ui.audio_menu_btn.y * sy,
                       ui.audio_menu_btn.w * sx, ui.audio_menu_btn.h * sy,
                       0, 0, 1, 1, 0.24f, 0.27f, 0.31f, 0.96f);
        append_text_px(batch, draw_w, draw_h, sx, sy, menu_label,
                       ui.audio_menu_btn.x + 8.0f, ui.audio_menu_btn.y + 4.0f, 2.0f, false, 0.95f, 0.96f, 0.98f, 1.0f);

        if (s.audio_menu_open) {
            float drop_h = static_cast<float>(s.audio_tracks.size() + 3) * 24.0f + 10.0f;
            append_quad_px(batch, draw_w, draw_h, 8.0f * sx, (ui.menu_bar.y + ui.menu_bar.h) * sy,
                           (ui.preset_12_rect.w + 4.0f) * sx, drop_h * sy, 0, 0, 1, 1, 0.15f, 0.16f, 0.19f, 0.97f);

            for (size_t i = 0; i < s.audio_tracks.size() && i < ui.audio_item_rects.size(); ++i) {
                const auto& r = ui.audio_item_rects[i];
                const auto& tr = s.audio_tracks[i];
                append_quad_px(batch, draw_w, draw_h, r.x * sx, r.y * sy, r.w * sx, r.h * sy, 0, 0, 1, 1,
                               tr.selected ? 0.22f : 0.20f, tr.selected ? 0.45f : 0.22f, tr.selected ? 0.31f : 0.24f, 0.96f);
                std::string line = (tr.selected ? "[X] " : "[ ] ") + ui_text(tr.label);
                append_text_px(batch, draw_w, draw_h, sx, sy, line, r.x + 6.0f, r.y + 4.0f, 2.0f, false, 0.95f, 0.96f, 0.98f, 1.0f);
            }

            append_quad_px(batch, draw_w, draw_h, ui.preset_12_rect.x * sx, ui.preset_12_rect.y * sy,
                           ui.preset_12_rect.w * sx, ui.preset_12_rect.h * sy, 0, 0, 1, 1, 0.25f, 0.28f, 0.33f, 0.96f);
            append_text_px(batch, draw_w, draw_h, sx, sy, "DEFAULT TRACK 1 & 2",
                           ui.preset_12_rect.x + 6.0f, ui.preset_12_rect.y + 4.0f, 2.0f, false, 0.95f, 0.96f, 0.98f, 1.0f);

            append_quad_px(batch, draw_w, draw_h, ui.preset_all_rect.x * sx, ui.preset_all_rect.y * sy,
                           ui.preset_all_rect.w * sx, ui.preset_all_rect.h * sy, 0, 0, 1, 1, 0.25f, 0.28f, 0.33f, 0.96f);
            append_text_px(batch, draw_w, draw_h, sx, sy, "ALL TRACKS",
                           ui.preset_all_rect.x + 6.0f, ui.preset_all_rect.y + 4.0f, 2.0f, false, 0.95f, 0.96f, 0.98f, 1.0f);

            append_quad_px(batch, draw_w, draw_h, ui.preset_mute_rect.x * sx, ui.preset_mute_rect.y * sy,
                           ui.preset_mute_rect.w * sx, ui.preset_mute_rect.h * sy, 0, 0, 1, 1, 0.33f, 0.20f, 0.20f, 0.96f);
            append_text_px(batch, draw_w, draw_h, sx, sy, "MUTE ALL",
                           ui.preset_mute_rect.x + 6.0f, ui.preset_mute_rect.y + 4.0f, 2.0f, false, 0.95f, 0.96f, 0.98f, 1.0f);
        }

        append_quad_px(batch, draw_w, draw_h, 0.0f, (static_cast<float>(win_h) - 82.0f) * sy,
                       static_cast<float>(win_w) * sx, 82.0f * sy, 0, 0, 1, 1, 0.09f, 0.11f, 0.13f, 0.88f);

        append_quad_px(batch, draw_w, draw_h, ui.scrubber_track.x * sx, ui.scrubber_track.y * sy,
                       ui.scrubber_track.w * sx, ui.scrubber_track.h * sy, 0, 0, 1, 1, 0.27f, 0.30f, 0.34f, 0.96f);

        float ratio = 0.0f;
        if (s.info.total_frames > 0) {
            ratio = std::clamp(static_cast<float>(s.info.current_frame) / static_cast<float>(s.info.total_frames), 0.0f, 1.0f);
        }
        float fill_w = ui.scrubber_track.w * ratio;
        append_quad_px(batch, draw_w, draw_h, ui.scrubber_track.x * sx, ui.scrubber_track.y * sy,
                       fill_w * sx, ui.scrubber_track.h * sy, 0, 0, 1, 1, 0.29f, 0.65f, 0.96f, 1.0f);

        float knob_x = ui.scrubber_track.x + fill_w - 6.0f;
        append_quad_px(batch, draw_w, draw_h, knob_x * sx, (ui.scrubber_track.y - 3.0f) * sy,
                       12.0f * sx, (ui.scrubber_track.h + 6.0f) * sy, 0, 0, 1, 1, 0.96f, 0.97f, 0.99f, 1.0f);

        append_quad_px(batch, draw_w, draw_h, ui.btn_play_pause.x * sx, ui.btn_play_pause.y * sy,
                       ui.btn_play_pause.w * sx, ui.btn_play_pause.h * sy, 0, 0, 1, 1,
                       s.is_playing ? 0.25f : 0.73f, s.is_playing ? 0.59f : 0.37f, s.is_playing ? 0.37f : 0.22f, 0.96f);
        append_text_px(batch, draw_w, draw_h, sx, sy, s.is_playing ? "PAUSE" : "PLAY",
                       ui.btn_play_pause.x + ui.btn_play_pause.w * 0.5f, ui.btn_play_pause.y + 10.0f, 2.0f, true, 0.96f, 0.97f, 0.99f, 1.0f);

        append_quad_px(batch, draw_w, draw_h, ui.btn_loop.x * sx, ui.btn_loop.y * sy,
                       ui.btn_loop.w * sx, ui.btn_loop.h * sy, 0, 0, 1, 1,
                       s.loop_enabled ? 0.22f : 0.25f, s.loop_enabled ? 0.45f : 0.27f, s.loop_enabled ? 0.69f : 0.31f, 0.96f);
        append_text_px(batch, draw_w, draw_h, sx, sy, s.loop_enabled ? "LOOP ON" : "LOOP OFF",
                       ui.btn_loop.x + ui.btn_loop.w * 0.5f, ui.btn_loop.y + 10.0f, 2.0f, true, 0.96f, 0.97f, 0.99f, 1.0f);

        append_quad_px(batch, draw_w, draw_h, ui.btn_inspect.x * sx, ui.btn_inspect.y * sy,
                       ui.btn_inspect.w * sx, ui.btn_inspect.h * sy, 0, 0, 1, 1,
                       s.inspector_open ? 0.47f : 0.25f, s.inspector_open ? 0.37f : 0.27f, s.inspector_open ? 0.69f : 0.31f, 0.96f);
        append_text_px(batch, draw_w, draw_h, sx, sy, "INSPECT",
                       ui.btn_inspect.x + ui.btn_inspect.w * 0.5f, ui.btn_inspect.y + 10.0f, 2.0f, true, 0.96f, 0.97f, 0.99f, 1.0f);

        const bool remote_on = remote.access() != control::Access::Off;
        append_quad_px(batch, draw_w, draw_h, ui.btn_companion.x * sx, ui.btn_companion.y * sy,
                       ui.btn_companion.w * sx, ui.btn_companion.h * sy, 0, 0, 1, 1,
                       remote_on ? 0.22f : 0.25f, remote_on ? 0.45f : 0.27f, remote_on ? 0.42f : 0.31f, 0.96f);
        append_text_px(batch, draw_w, draw_h, sx, sy,
                       !remote_on ? "COMPANION: OFF" : remote.access() == control::Access::Network ? "COMPANION: NETWORK" : "COMPANION: THIS COMPUTER",
                       ui.btn_companion.x + ui.btn_companion.w * 0.5f, ui.btn_companion.y + 10.0f, 2.0f, true, 0.96f, 0.97f, 0.99f, 1.0f);

        append_quad_px(batch, draw_w, draw_h, ui.btn_log.x * sx, ui.btn_log.y * sy, ui.btn_log.w * sx, ui.btn_log.h * sy, 0, 0, 1, 1, 0.25f, 0.27f, 0.31f, 0.96f);
        append_text_px(batch, draw_w, draw_h, sx, sy, "LOG", ui.btn_log.x + ui.btn_log.w * 0.5f, ui.btn_log.y + 10.0f, 2.0f, true, 0.96f, 0.97f, 0.99f, 1.0f);
        if (ui.last_time.w > 0.0f) {
            for (const RectF& r : {ui.last_time, ui.last_time_close})
                append_quad_px(batch, draw_w, draw_h, r.x * sx, r.y * sy, r.w * sx, r.h * sy, 0, 0, 1, 1, 0.45f, 0.30f, 0.12f, 0.96f);
            append_text_px(batch, draw_w, draw_h, sx, sy, "CLOSED UNEXPECTEDLY LAST TIME. CLICK HERE TO SEE THE LOG.", ui.last_time.x + 10.0f, ui.last_time.y + 7.0f, 2.0f, false, 0.96f, 0.97f, 0.99f, 1.0f);
            append_text_px(batch, draw_w, draw_h, sx, sy, "X", ui.last_time_close.x + 14.0f, ui.last_time_close.y + 7.0f, 2.0f, true, 0.96f, 0.97f, 0.99f, 1.0f);
        }
    }

    flush_batch(white_tex, batch);
    glBindVertexArray(0);
    glDisable(GL_BLEND);
}

WLC_USE_FAST_GPU

int main(int argc, char** argv) {
    // Mätningar (--check) ska inte ha någon logg.
    if (std::none_of(argv + 1, argv + argc, [](const char* a) { return !std::strcmp(a, "--check"); })) {
        crashlog::start("WLC Player", WLC_VERSION);
        crashlog::listen_to_ffmpeg();
    }
#if defined(_WIN32)
    SDL_SetHint("SDL_WINDOWS_DPI_SCALING", "1"); // skarp bild och läsbar text på skalade skärmar
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        std::cerr << "SDL_Init error: " << SDL_GetError() << "\n";
        return 1;
    }

    SDL_EventState(SDL_DROPFILE, SDL_ENABLE);

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    SDL_Window* window = SDL_CreateWindow(
        "WLC Player",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        1120, 700,
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI
    );
    SDL_GLContext gl_context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!gl_context || SDL_GL_MakeCurrent(window, gl_context) != 0 || !load_gl()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "WLC Player", "OpenGL 3.2 is required. Update the graphics driver and try again.", nullptr);
        return 1;
    }
    SDL_GL_SetSwapInterval(1);
    crashlog::info("Graphics: " + std::string(reinterpret_cast<const char*>(glGetString(GL_RENDERER))) + ", OpenGL " + reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    auto screen_ptr = std::make_unique<DeepScreen>();
    DeepScreen& screen = *screen_ptr;
    screen.open(window);

    PlayerState player;

    std::string logo_path = find_logo_asset_path();
    if (!logo_path.empty()) {
        player.logo = load_logo_file(logo_path);
    }

    // --check <sekunder> <fil>: spela, skriv ut mätvärden och avsluta. --shot <fil.ppm> sparar sista bilden.
    double check_sec = 0;
    std::string open_path, shot_path;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--check" && i + 1 < argc) check_sec = std::atof(argv[++i]);
        else if (a == "--shot" && i + 1 < argc) shot_path = argv[++i];
        else if (a == "--inspect") player.inspector_open = true;
        else open_path = a;
    }
    if (!open_path.empty()) {
        if (open_media(player, open_path)) {
            SDL_SetWindowTitle(window, ("WLC Player - " + player.info.filename).c_str());
        }
    }

    // Varje fönster får en egen port, så att flera spelare kan styras var för sig. Vid mätning ska inget annat köras.
    control::Remote remote("WLC Player", 4876, 4);
    std::vector<bool> before_mute;
    std::string remote_status;
    if (check_sec <= 0) remote.start();

    bool running = true, dirty = true, controls_were_visible = false;
    const auto check_start = std::chrono::steady_clock::now();
    const double check_cpu = cpu_seconds();
    while (running) {
        crashlog::alive();
        int win_w = 0, win_h = 0;
        SDL_GetWindowSize(window, &win_w, &win_h);
        UILayout ui = compute_ui_layout(player, win_w, win_h);

        auto now = std::chrono::steady_clock::now();
        double idle_sec = std::chrono::duration<double>(now - player.last_mouse_move).count();
        bool controls_visible = (idle_sec < 3.0) || player.dragging_scrubber || player.audio_menu_open;

        if (poll_disk_throughput(player) && player.inspector_open) dirty = true;

        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            dirty = true;
            if (event.type == SDL_QUIT) {
                running = false;
            } else if (event.type == SDL_DROPFILE && event.drop.file) {
                if (open_media(player, event.drop.file)) {
                    SDL_SetWindowTitle(window, ("WLC Player - " + player.info.filename).c_str());
                }
                SDL_free(event.drop.file);
                player.last_mouse_move = std::chrono::steady_clock::now();
            } else if (event.type == SDL_MOUSEMOTION) {
                player.last_mouse_move = std::chrono::steady_clock::now();
                if (player.dragging_scrubber && ui.scrubber_track.w > 0.0f) {
                    float mx = static_cast<float>(event.motion.x);
                    float r = std::clamp((mx - ui.scrubber_track.x) / ui.scrubber_track.w, 0.0f, 1.0f);
                    player.pending_seek = r;
                }
            } else if (event.type == SDL_MOUSEBUTTONDOWN && event.button.button == SDL_BUTTON_LEFT) {
                player.last_mouse_move = std::chrono::steady_clock::now();
                float mx = static_cast<float>(event.button.x);
                float my = static_cast<float>(event.button.y);

                bool handled = false;
                if (controls_visible) {
                    if (point_in_rect(mx, my, ui.audio_menu_btn)) {
                        player.audio_menu_open = !player.audio_menu_open;
                        handled = true;
                    } else if (player.audio_menu_open) {
                        for (size_t i = 0; i < player.audio_tracks.size() && i < ui.audio_item_rects.size(); ++i) {
                            if (point_in_rect(mx, my, ui.audio_item_rects[i])) {
                                player.audio_tracks[i].selected = !player.audio_tracks[i].selected;
                                sync_audio_selection(player);
                                handled = true;
                                break;
                            }
                        }
                        if (!handled && point_in_rect(mx, my, ui.preset_12_rect)) {
                            for (auto& tr : player.audio_tracks) {
                                tr.selected = (tr.track_number == 1 || tr.track_number == 2);
                            }
                            sync_audio_selection(player);
                            handled = true;
                        } else if (!handled && point_in_rect(mx, my, ui.preset_all_rect)) {
                            for (auto& tr : player.audio_tracks) tr.selected = true;
                            sync_audio_selection(player);
                            handled = true;
                        } else if (!handled && point_in_rect(mx, my, ui.preset_mute_rect)) {
                            for (auto& tr : player.audio_tracks) tr.selected = false;
                            sync_audio_selection(player);
                            handled = true;
                        } else {
                            player.audio_menu_open = false;
                        }
                    }

                    if (!handled && point_in_rect(mx, my, ui.scrubber_track) && ui.scrubber_track.w > 0.0f) {
                        player.dragging_scrubber = true;
                        float r = std::clamp((mx - ui.scrubber_track.x) / ui.scrubber_track.w, 0.0f, 1.0f);
                        player.pending_seek = r;
                        handled = true;
                    } else if (!handled && point_in_rect(mx, my, ui.btn_play_pause)) {
                        toggle_play(player);
                        handled = true;
                    } else if (!handled && point_in_rect(mx, my, ui.btn_loop)) {
                        player.loop_enabled = !player.loop_enabled;
                        handled = true;
                    } else if (!handled && point_in_rect(mx, my, ui.btn_inspect)) {
                        player.inspector_open = !player.inspector_open;
                        handled = true;
                    } else if (!handled && point_in_rect(mx, my, ui.btn_companion)) {
                        remote.set_access(remote.access() == control::Access::ThisComputer ? control::Access::Network
                                        : remote.access() == control::Access::Network ? control::Access::Off : control::Access::ThisComputer);
                        handled = true;
                    } else if (!handled && point_in_rect(mx, my, ui.btn_log)) {
                        crashlog::show();
                        handled = true;
                    } else if (!handled && ui.last_time.w > 0.0f && (point_in_rect(mx, my, ui.last_time) || point_in_rect(mx, my, ui.last_time_close))) {
                        if (point_in_rect(mx, my, ui.last_time)) crashlog::show();
                        crashlog::dismiss();
                        handled = true;
                    }
                }
                (void)handled;
            } else if (event.type == SDL_MOUSEBUTTONUP && event.button.button == SDL_BUTTON_LEFT) {
                player.dragging_scrubber = false;
            } else if (event.type == SDL_KEYDOWN) {
                player.last_mouse_move = std::chrono::steady_clock::now();
                if (event.key.keysym.sym == SDLK_i) {
                    player.inspector_open = !player.inspector_open;
                } else if (event.key.keysym.sym == SDLK_SPACE) {
                    toggle_play(player);
                } else if (event.key.keysym.sym == SDLK_F11 || event.key.keysym.sym == SDLK_f ||
                           (event.key.keysym.sym == SDLK_ESCAPE && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP))) {
                    // Windows kan bara visa 10 bitar när bilden täcker hela skärmen (om HDR är av).
                    const bool full = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
                    SDL_SetWindowFullscreen(window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                } else if (event.key.keysym.sym == SDLK_l) {
                    player.loop_enabled = !player.loop_enabled;
                }
            }
        }

        if (remote.update([&](const std::string& cmd, const nlohmann::json& args) { run_command(player, before_mute, cmd, args); })) dirty = true;
        if (player.inspector_open && remote.status() != remote_status) { remote_status = remote.status(); dirty = true; }

        if (player.pending_seek >= 0.0f) {
            sync_transport(player); // tysta ljudet medan man drar i tidslinjen
            seek_to(player, static_cast<double>(player.pending_seek) * player.info.duration_sec);
            player.pending_seek = -1.0f;
            dirty = true;
        }
        sync_transport(player);
        if (update_playback(player)) dirty = true;
        crashlog::state("Player", !player.media_open ? "no file" : player.is_playing ? "playing" : "paused");
        if (remote.due(std::chrono::milliseconds(100))) remote.publish(remote_state(player));
        if (controls_visible != controls_were_visible) { controls_were_visible = controls_visible; dirty = true; }

        // Rita bara när något ändrats, så vilar CPU och GPU däremellan.
        if (dirty) {
            int draw_w = 0, draw_h = 0;
            SDL_GL_GetDrawableSize(window, &draw_w, &draw_h);
            screen.begin(draw_w, draw_h, player.has_picture ? player.shown.depth : 8);
            render_scene(window, player, screen, remote, ui, controls_visible);
            dirty = false;
            if (check_sec > 0 && !shot_path.empty() &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - check_start).count() >= check_sec - 0.2) {
                // Fler än 8 bitar i ytan ger en bild med 16 bitar, så att det går att se att inget rundats bort.
                const int w = draw_w, h = draw_h, bytes = screen.surface_bits() > 8 ? 2 : 1;
                std::vector<uint8_t> px(static_cast<size_t>(w) * h * 3 * bytes);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glReadPixels(0, 0, w, h, GL_RGB, bytes == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE, px.data());
                if (bytes == 2) for (size_t i = 0; i + 1 < px.size(); i += 2) std::swap(px[i], px[i + 1]);
                std::ofstream out(shot_path, std::ios::binary);
                out << "P6\n" << w << " " << h << (bytes == 2 ? "\n65535\n" : "\n255\n");
                for (int y = h - 1; y >= 0; --y) out.write(reinterpret_cast<const char*>(&px[static_cast<size_t>(y) * w * 3 * bytes]), w * 3 * bytes);
                shot_path.clear();
            }
            screen.present();
        } else {
            SDL_WaitEventTimeout(nullptr, player.audio_running || (player.media_open && !player.cued) ? 2 : 50);
        }

        if (check_sec > 0) {
            const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - check_start).count();
            if (wall >= check_sec) {
                std::printf("presented=%llu dropped=%llu worst_sync_ms=%.1f worst_gap_ms=%.0f fps=%.2f/%.2f audio_tracks=%zu cpu=%.0f%% depth=%d window=%d display=%d\n",
                            (unsigned long long)player.presented, (unsigned long long)player.dropped, player.worst_sync * 1000, player.worst_gap * 1000,
                            player.info.actual_fps, player.info.fps, player.audio_tracks.size(),
                            100.0 * (cpu_seconds() - check_cpu) / wall, player.info.bit_depth, screen.surface_bits(), screen.display_bits());
                running = false;
            }
        }
    }

    remote.stop();
    close_media(player);
    glDeleteTextures(4, player.video_tex);
    glDeleteBuffers(12, &player.upload_buf[0][0]);
    if (player.wlc1_prog) {
        glDeleteProgram(player.wlc1_prog);
        glDeleteVertexArrays(1, &player.wlc1_vao);
        glDeleteFramebuffers(1, &player.wlc1_fbo);
        glDeleteBuffers(3, player.wlc1_buf);
        glDeleteTextures(6, &player.wlc1_tex[0][0]);
    }
    if (player.logo.id != 0) glDeleteTextures(1, &player.logo.id);

    screen_ptr.reset();
    SDL_GL_DeleteContext(gl_context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    crashlog::stop();
    return 0;
}
