#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

// Gemensam konverteringsmotor: alla format in, alla format ut, via samma väg.
enum class TargetCodec {
    WLC1 = 0,
    WLC2,
    ProRes4444,
    ProRes422HQ,
    HAP,
    HAPAlpha,
    H264,
    NotchLC,
    DXV,
    DXVAlpha,
    DXVHQ,
    DXVHQAlpha,
    Count
};

struct TranscodeOptions {
    std::string input;
    std::string output;
    TargetCodec target = TargetCodec::WLC2;
    int wlc1_quality = 2;
    const std::atomic<bool>* cancel = nullptr;
    std::function<void(float, const std::string&)> progress;
};

struct TranscodeResult {
    bool ok = false;
    std::string message;
    bool has_alpha = false;
    int audio_tracks = 0;
    uint64_t frames = 0;
};

const char* codec_suffix_and_ext(TargetCodec codec);
TranscodeResult transcode_file(const TranscodeOptions& options);
