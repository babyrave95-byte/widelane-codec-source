#pragma once
// Ljudmotor för WLC Player. Läser ljudet oberoende av bilden, mixar valda spår
// samplingsexakt och är masterklocka för uppspelningen.
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class AudioEngine {
public:
    static constexpr int RATE = 48000;
    struct TrackInfo { std::string label; int sample_rate = 0; int channels = 0; };

    AudioEngine();
    ~AudioEngine();

    // start_sec = filens gemensamma nollpunkt för ljud och bild.
    bool open(const std::string& path, bool wlc2, double start_sec, std::string& error);
    void close();
    const std::vector<TrackInfo>& tracks() const { return info_; }
    void select(size_t track, bool on);

    void play();
    void pause();
    void seek(double sec);
    // Skarvfri loop: varv n börjar exakt vid n * length_sec. Ljud efter längden klipps, saknat blir tystnad.
    void set_loop(bool on, double length_sec);
    // Uppspelningstid i sekunder sedan klippets början. Fortsätter att öka varv efter varv.
    double clock();
    std::vector<float> waveform();

    // Mixar nästa block (stereo float) utan ljudkort. Används av uppspelningstråden och testerna.
    void render(float* out, int frames);

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
    std::vector<TrackInfo> info_;
};
