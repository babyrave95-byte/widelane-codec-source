// Kommandoradsversion av batch-transcodern. Samma motor som GUI:t.
#include "wlc_transcode.h"
#include <cstdio>
#include <string>
#include <filesystem>
extern "C" {
#include <libavutil/log.h>
}

int main(int argc, char** argv) {
    av_log_set_level(AV_LOG_ERROR);
    static const char* names[] = {"wlc1", "wlc2", "prores4444", "prores422", "hap", "hapalpha", "h264", "notchlc", "dxv", "dxvalpha", "dxvhq", "dxvhqalpha"};
    if (argc < 4) {
        std::puts("Usage: wlc-transcode <codec> <output folder> <file> [more files...]\n"
                  "Codecs: wlc1 wlc2 prores4444 prores422 hap hapalpha h264 notchlc dxv dxvalpha dxvhq dxvhqalpha\n"
                  "wlc1:1 to wlc1:4 sets the WLC1 quality (1 compact, 2 standard, 3 high, 4 master)");
        return 2;
    }
    int target = -1, quality = 2;
    std::string codec = argv[1];
    if (codec.size() == 6 && codec.rfind("wlc1:", 0) == 0 && codec[5] >= '1' && codec[5] <= '4') {
        quality = codec[5] - '0';
        codec.resize(4);
    }
    for (int i = 0; i < int(TargetCodec::Count); ++i) if (codec == names[i]) target = i;
    if (target < 0) { std::fprintf(stderr, "Unknown codec: %s\n", argv[1]); return 2; }
    int failed = 0;
    for (int i = 3; i < argc; ++i) {
        TranscodeOptions o;
        o.input = argv[i];
        o.target = static_cast<TargetCodec>(target);
        o.wlc1_quality = quality;
        o.output = (std::filesystem::path(argv[2]) /
                    (std::filesystem::path(argv[i]).stem().string() + codec_suffix_and_ext(o.target))).string();
        const TranscodeResult r = transcode_file(o);
        std::printf("%s  %s -> %s: %s\n", r.ok ? "OK  " : "FAIL", argv[i], o.output.c_str(), r.message.c_str());
        if (!r.ok) ++failed;
    }
    return failed ? 1 : 0;
}
