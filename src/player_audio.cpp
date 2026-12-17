#include "player_audio.h"
#include "wlc2_ffmpeg.h"
#include <SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
}

namespace {
using Clock = std::chrono::steady_clock;
constexpr int BLOCK = 512;
constexpr int DEVICE_BUFFER = 1024;
constexpr int QUEUE_TARGET = AudioEngine::RATE * 15 / 100; // 150 ms framförhållning

struct Track {
    int key = -1;
    AVCodecContext* dec = nullptr;
    SwrContext* swr = nullptr;
    AVRational tb{1, 48000};
    bool selected = true;
    bool synced = false;        // har fått sin första tidsstämpel efter sökning
    std::vector<float> fifo;    // stereo, börjar vid tidpunkten 'head'
    int64_t head = 0;
    int64_t end() const { return head + int64_t(fifo.size() / 2); }
};
}

struct AudioEngine::Impl {
    std::mutex mtx; // skyddar allt nedan
    std::vector<Track> tracks;
    AVFormatContext* fmt = nullptr;
    wlc2fmt::StreamReader reader;
    std::vector<size_t> index; // ljudpaketens plats i WLC2-filen
    size_t cursor = 0;
    bool wlc2 = false, eof = false;
    double start = 0;
    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    SDL_AudioDeviceID dev = 0;
    std::thread thread;
    std::atomic<bool> quit{false};
    bool playing = false;
    int64_t pos = 0;     // nästa sample att mixa
    int64_t base = 0;    // position vid senaste sökning
    double now_sec = 0;  // utjämnad klocka
    bool looping = false;
    double lap_len = 0;  // ett varv i sekunder, 0 = okänt
    int64_t lap = 0;     // varvet som mixas just nu
    Clock::time_point last = Clock::now();
    std::vector<float> wave;

    ~Impl() { av_packet_free(&pkt); av_frame_free(&frame); }

    // Varvets första sample. Räknas om från början varje gång, så att avrundning aldrig ger drift.
    int64_t origin(int64_t n) const { return std::llround(double(n) * lap_len * RATE); }

    void reset_tracks(int64_t at) {
        for (auto& t : tracks) {
            avcodec_flush_buffers(t.dec);
            swr_init(t.swr); // tömmer resamplerns historik
            t.fifo.clear();
            t.head = at;
            t.synced = false;
        }
        eof = false;
    }

    void push(Track& t, const AVFrame* f) {
        if (f && f->pts != AV_NOPTS_VALUE) {
            const int64_t at = std::llround((double(f->pts) * av_q2d(t.tb) - start) * RATE) + origin(lap);
            const int64_t gap = at - t.end();
            if (!t.synced && gap < 0) {
                // Paketet börjar före sökpunkten: låt köns början ligga där, render() kastar det gamla.
                t.head = at;
            } else if (gap > (t.synced ? RATE / 20 : 0) && gap < int64_t(RATE) * 3600 * 24) {
                if (t.fifo.empty()) t.head = at; // tystnad före första ljudet
                else t.fifo.resize(t.fifo.size() + size_t(gap) * 2, 0.0f);
            }
        }
        if (f) t.synced = true;
        const int max = swr_get_out_samples(t.swr, f ? f->nb_samples : 0);
        if (max <= 0) return;
        const size_t old = t.fifo.size();
        t.fifo.resize(old + size_t(max) * 2);
        uint8_t* out[1] = {reinterpret_cast<uint8_t*>(t.fifo.data() + old)};
        const int n = swr_convert(t.swr, out, max, f ? const_cast<const uint8_t**>(f->extended_data) : nullptr, f ? f->nb_samples : 0);
        t.fifo.resize(old + size_t(std::max(0, n)) * 2);
    }

    void decode(Track& t, const AVPacket* p) {
        if (avcodec_send_packet(t.dec, p) < 0) return;
        while (avcodec_receive_frame(t.dec, frame) >= 0) push(t, frame);
        if (!p) push(t, nullptr);
    }

    void read_packet() {
        if (wlc2) {
            if (cursor >= index.size()) { eof = true; }
            else {
                wlc2fmt::Packet p;
                std::string e;
                if (reader.packet(index[cursor++], p, e, false) && !p.bytes.empty() && av_new_packet(pkt, int(p.bytes.size())) >= 0) {
                    std::memcpy(pkt->data, p.bytes.data(), p.bytes.size());
                    pkt->pts = pkt->dts = p.pts;
                    for (auto& t : tracks) if (t.key == int(p.stream_id)) decode(t, pkt);
                    av_packet_unref(pkt);
                }
            }
        } else if (av_read_frame(fmt, pkt) < 0) {
            eof = true;
        } else {
            for (auto& t : tracks) if (t.key == pkt->stream_index) decode(t, pkt);
            av_packet_unref(pkt);
        }
        if (eof) for (auto& t : tracks) decode(t, nullptr);
    }

    void mix(float* out, int frames) {
        while (frames > 0) {
            int n = frames;
            if (looping && lap_len > 0) {
                const int64_t left = origin(lap + 1) - pos;
                if (left <= 0) { // nästa varv tar vid på exakt nästa sample
                    ++lap;
                    position_file(0);
                    reset_tracks(origin(lap));
                    continue;
                }
                n = int(std::min<int64_t>(n, left));
            }
            mix_part(out, n);
            out += n * 2;
            frames -= n;
        }
    }

    void mix_part(float* out, int frames) {
        std::memset(out, 0, size_t(frames) * 2 * sizeof(float));
        const int64_t until = pos + frames;
        auto hungry = [&] {
            for (const auto& t : tracks) if (t.end() < until) return true;
            return false;
        };
        while (!eof && hungry()) read_packet();
        for (auto& t : tracks) {
            const int64_t from = std::max(pos, t.head), to = std::min(until, t.end());
            if (t.selected)
                for (int64_t s = from; s < to; ++s) {
                    out[(s - pos) * 2]     += t.fifo[size_t(s - t.head) * 2];
                    out[(s - pos) * 2 + 1] += t.fifo[size_t(s - t.head) * 2 + 1];
                }
            const int64_t used = std::clamp<int64_t>(until - t.head, 0, int64_t(t.fifo.size() / 2));
            t.fifo.erase(t.fifo.begin(), t.fifo.begin() + ptrdiff_t(used * 2));
            t.head += used;
            if (t.fifo.empty() && t.head < until && (t.synced || eof)) t.head = until;
        }
        for (int i = 0; i < frames * 2; ++i) out[i] = std::clamp(out[i], -1.0f, 1.0f);
        pos = until;
    }

    // Flyttar till en tid på den löpande tidslinjen, inom varv n.
    void seek(double sec, int64_t n) {
        now_sec = std::max(0.0, sec);
        pos = base = std::llround(now_sec * RATE);
        lap = n;
        last = Clock::now();
        if (dev) SDL_ClearQueuedAudio(dev);
        position_file(std::max(0.0, now_sec - double(lap) * lap_len));
        reset_tracks(pos);
    }

    void set_loop(bool on, double length) {
        length = length * RATE >= 1.0 ? length : 0.0;
        if (on == looping && length == lap_len) return;
        const int64_t mixed_lap = lap, end = origin(lap + 1);
        const bool same = length == lap_len, ahead = lap_len > 0 && pos > end;
        // Ljudet är mixat en bit i förväg. Har det redan passerat skarven måste den biten göras om.
        const int64_t heard = same && lap_len > 0 ? std::min<int64_t>(lap, int64_t(now_sec / lap_len + 1e-9)) : 0;
        looping = on;
        lap_len = length;
        if (!same) {
            if (mixed_lap > 0 || pos > origin(1)) seek(now_sec, length > 0 && on ? int64_t(now_sec / length + 1e-9) : 0);
        } else if (heard != mixed_lap || ahead) {
            seek(now_sec, heard);
        }
    }

    void position_file(double target) {
        if (wlc2) {
            // Sista paketet per spår som börjar vid eller före målet.
            cursor = index.size();
            for (const auto& t : tracks) {
                size_t found = index.size();
                for (size_t i = 0; i < index.size(); ++i) {
                    const auto& ix = reader.index()[index[i]];
                    if (int(ix.stream_id) != t.key) continue;
                    if (found == index.size() || double(ix.pts) * av_q2d(t.tb) - start <= target) found = i; else break;
                }
                cursor = std::min(cursor, found);
            }
        } else if (fmt && !tracks.empty()) {
            // Komprimerat ljud (AAC m.fl.) behöver några paket för att svänga in. mix() kastar det som ligger före målet.
            const double early = (target + start - 0.1) / av_q2d(tracks[0].tb);
            if (av_seek_frame(fmt, tracks[0].key, int64_t(std::floor(early)), AVSEEK_FLAG_BACKWARD) < 0)
                av_seek_frame(fmt, -1, int64_t((target + start) * AV_TIME_BASE), AVSEEK_FLAG_BACKWARD);
        }
    }

    void clear() {
        for (auto& t : tracks) { swr_free(&t.swr); avcodec_free_context(&t.dec); }
        tracks.clear();
        avformat_close_input(&fmt);
        reader.close();
        index.clear();
        cursor = 0;
        wlc2 = eof = playing = false;
        pos = base = lap = 0;
        now_sec = start = lap_len = 0;
        looping = false;
        wave.clear();
    }

    void loop() {
        std::vector<float> buf(BLOCK * 2);
        while (!quit) {
            bool worked = false;
            {
                std::lock_guard<std::mutex> lock(mtx);
                if (dev && playing && !tracks.empty() && SDL_GetQueuedAudioSize(dev) < QUEUE_TARGET * 2 * sizeof(float)) {
                    mix(buf.data(), BLOCK);
                    SDL_QueueAudio(dev, buf.data(), Uint32(buf.size() * sizeof(float)));
                    for (int i = 0; i < BLOCK; i += 128) wave.push_back(0.5f * (buf[size_t(i) * 2] + buf[size_t(i) * 2 + 1]));
                    if (wave.size() > 160) wave.erase(wave.begin(), wave.end() - 160);
                    worked = true;
                }
            }
            if (!worked) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
};

AudioEngine::AudioEngine() : d_(new Impl) {}
AudioEngine::~AudioEngine() {
    close();
    if (d_->dev) SDL_CloseAudioDevice(d_->dev);
}

bool AudioEngine::open(const std::string& path, bool wlc2, double start_sec, std::string& error) {
    close();
    Impl& d = *d_;
    std::lock_guard<std::mutex> lock(d.mtx);
    d.wlc2 = wlc2;
    d.start = start_sec;
    auto add = [&](int key, AVCodecContext* dec, AVRational tb, const std::string& codec) {
        Track t;
        t.key = key;
        t.dec = dec;
        t.tb = tb;
        AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&t.swr, &stereo, AV_SAMPLE_FMT_FLT, RATE, &dec->ch_layout, dec->sample_fmt, dec->sample_rate, 0, nullptr) < 0 ||
            swr_init(t.swr) < 0) {
            // T.ex. 16 kanaler i ett spår: säg till i stället för att vara tyst utan förklaring.
            error = "Audio track " + std::to_string(info_.size() + 1) + " has an unsupported channel layout and is not monitored";
            swr_free(&t.swr);
            avcodec_free_context(&dec);
            return;
        }
        info_.push_back({"TRACK " + std::to_string(info_.size() + 1) + " (" + codec + " " +
                         std::to_string(dec->ch_layout.nb_channels) + "CH)", dec->sample_rate, dec->ch_layout.nb_channels});
        d.tracks.push_back(std::move(t));
    };
    if (wlc2) {
        if (!d.reader.open(path, error)) return false;
        for (const auto& s : d.reader.streams()) {
            if (s.kind != wlc2fmt::Kind::Audio) continue;
            if (AVCodecContext* dec = wlc2ff::open_pcm_decoder(s)) add(int(s.id), dec, dec->pkt_timebase, "PCM");
        }
        for (size_t i = 0; i < d.reader.index().size(); ++i)
            for (const auto& t : d.tracks) if (t.key == int(d.reader.index()[i].stream_id)) d.index.push_back(i);
    } else {
        if (avformat_open_input(&d.fmt, path.c_str(), nullptr, nullptr) < 0) { error = "Could not open audio"; return false; }
        const int level = av_log_get_level();
        av_log_set_level(AV_LOG_QUIET);
        avformat_find_stream_info(d.fmt, nullptr);
        av_log_set_level(level);
        for (unsigned i = 0; i < d.fmt->nb_streams; ++i) {
            AVStream* st = d.fmt->streams[i];
            const AVCodec* codec = st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO ? avcodec_find_decoder(st->codecpar->codec_id) : nullptr;
            AVCodecContext* dec = codec ? avcodec_alloc_context3(codec) : nullptr;
            if (dec) {
                avcodec_parameters_to_context(dec, st->codecpar);
                dec->pkt_timebase = st->time_base;
                if (avcodec_open2(dec, codec, nullptr) < 0) avcodec_free_context(&dec);
            }
            if (!dec) { st->discard = AVDISCARD_ALL; continue; }
            wlc2ff::fix_layout(dec->ch_layout);
            add(int(i), dec, st->time_base, codec->name);
        }
    }
    if (!d.tracks.empty() && !d.dev && SDL_WasInit(SDL_INIT_AUDIO)) {
        SDL_AudioSpec want{}, have{};
        want.freq = RATE;
        want.format = AUDIO_F32SYS;
        want.channels = 2;
        want.samples = DEVICE_BUFFER;
        d.dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (!d.dev) error = std::string("No audio device: ") + SDL_GetError();
    }
    d.seek(0, 0);
    if (!d.thread.joinable() && d.dev) d.thread = std::thread([&d] { d.loop(); });
    return true;
}

void AudioEngine::close() {
    Impl& d = *d_;
    d.quit = true;
    if (d.thread.joinable()) d.thread.join();
    d.quit = false;
    if (d.dev) { SDL_PauseAudioDevice(d.dev, 1); SDL_ClearQueuedAudio(d.dev); }
    d.clear();
    info_.clear();
}

void AudioEngine::select(size_t track, bool on) {
    std::lock_guard<std::mutex> lock(d_->mtx);
    if (track < d_->tracks.size()) d_->tracks[track].selected = on;
}

void AudioEngine::play() {
    std::lock_guard<std::mutex> lock(d_->mtx);
    if (d_->playing) return;
    d_->playing = true;
    d_->last = Clock::now();
    if (d_->dev) SDL_PauseAudioDevice(d_->dev, 0);
}

void AudioEngine::pause() {
    clock(); // frys på aktuell tid
    std::lock_guard<std::mutex> lock(d_->mtx);
    d_->playing = false;
    if (d_->dev) SDL_PauseAudioDevice(d_->dev, 1);
}

void AudioEngine::seek(double sec) {
    std::lock_guard<std::mutex> lock(d_->mtx);
    d_->seek(sec, 0);
}

void AudioEngine::set_loop(bool on, double length_sec) {
    clock(); // räkna fram aktuell tid först
    std::lock_guard<std::mutex> lock(d_->mtx);
    d_->set_loop(on, length_sec);
}

double AudioEngine::clock() {
    Impl& d = *d_;
    std::lock_guard<std::mutex> lock(d.mtx);
    const auto now = Clock::now();
    if (d.playing) {
        d.now_sec += std::chrono::duration<double>(now - d.last).count();
        if (d.dev && d.pos > d.base) {
            // Ljudkortets position är facit. Små fel jämnas ut så att bilden inte hackar.
            const int64_t queued = int64_t(SDL_GetQueuedAudioSize(d.dev) / (2 * sizeof(float)));
            const double heard = std::max(double(d.base), double(d.pos - queued - DEVICE_BUFFER)) / RATE;
            const double err = heard - d.now_sec;
            d.now_sec += std::fabs(err) > 0.1 ? err : err * 0.03;
        }
    }
    d.last = now;
    return d.now_sec;
}

std::vector<float> AudioEngine::waveform() {
    std::lock_guard<std::mutex> lock(d_->mtx);
    return d_->wave;
}

void AudioEngine::render(float* out, int frames) {
    std::lock_guard<std::mutex> lock(d_->mtx);
    d_->mix(out, frames);
}
