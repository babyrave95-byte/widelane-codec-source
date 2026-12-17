// Spelar upp ljudet offline genom spelarens motor och skriver f32-stereo till stdout.
//   player-audio-test <fil> <start_sek> <längd_sek> [spårmask] [varvlängd_sek]
#include "player_audio.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc, char** argv) {
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc < 4) return 2;
    char sig[8]{};
    std::ifstream(argv[1], std::ios::binary).read(sig, 8);
    AudioEngine a;
    std::string e;
    if (!a.open(argv[1], !std::memcmp(sig, "WLC2FMT2", 8), 0.0, e)) { std::fprintf(stderr, "%s\n", e.c_str()); return 1; }
    const unsigned mask = argc > 4 ? unsigned(std::atoi(argv[4])) : ~0u;
    for (size_t i = 0; i < a.tracks().size(); ++i) a.select(i, (mask >> i) & 1);
    a.seek(std::atof(argv[2]));
    if (argc > 5) a.set_loop(true, std::atof(argv[5]));
    long left = long(std::atof(argv[3]) * AudioEngine::RATE);
    std::vector<float> buf(1024);
    while (left > 0) {
        const int n = left < 512 ? int(left) : 512;
        a.render(buf.data(), n);
        std::fwrite(buf.data(), sizeof(float), size_t(n) * 2, stdout);
        left -= n;
    }
}
