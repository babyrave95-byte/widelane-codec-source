// Kontrollerar att grafikkortet avkodar WLC1 till exakt samma pixlar som processorn. Kör på varje ny dator.
#define main player_main
#include "../src/player.cpp"
#undef main
#include <random>

int main(int, char**) {
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO) != 0) { std::printf("FAIL: %s\n", SDL_GetError()); return 1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_Window* window = SDL_CreateWindow("WLC1 GPU test", 0, 0, 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context) { std::printf("FAIL: %s\n", SDL_GetError()); return 1; }
    if (!load_gl()) { std::printf("FAIL: OpenGL 3.2 functions missing\n"); return 1; }
    GLint limit = 0;
    glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &limit);
    std::printf("%s, OpenGL %s, texture buffer limit %d\n", glGetString(GL_RENDERER), glGetString(GL_VERSION), limit);

    auto player = std::make_unique<PlayerState>();
    std::mt19937 rng(3);
    int cases = 0, failed = 0;
    for (const AVPixelFormat format : wlc1ff::PIXELS)
        for (auto size : {std::pair<int, int>{1, 1}, {31, 17}, {853, 481}, {3840, 2160}})
            for (int kind = 0; kind < 4; ++kind) for (int quality : {1, 4}) {
                if (size.first == 3840 && quality == 1) continue;
                const wlc1::Header h = wlc1ff::header_for(format, size.first, size.second);
                wlc1::Plane p[4];
                wlc1::layout(h, p);
                const int top = (1 << h.depth) - 1, bytes = h.depth > 8 ? 2 : 1;
                std::vector<uint8_t> src[4], cpu[4];
                const uint8_t* in[4] = {};
                uint8_t* out[4] = {};
                ptrdiff_t stride[4] = {};
                for (int i = 0; i < h.planes; ++i) {
                    stride[i] = ptrdiff_t(p[i].width) * bytes;
                    src[i].resize(size_t(stride[i]) * p[i].height);
                    cpu[i].resize(src[i].size());
                    for (uint32_t y = 0; y < p[i].height; ++y) for (uint32_t x = 0; x < p[i].width; ++x) {
                        // slump, toning med brus, hårda kanter, kanter med toning
                        const int ramp = int((uint64_t(x) * 5 + y * 3) % unsigned(top * 2));
                        const int tri = ramp > top ? 2 * top - ramp : ramp;
                        const int v = kind == 0 ? int(rng() % unsigned(top + 1)) : kind == 1 ? std::min(top, tri + int(rng() % 8))
                                    : kind == 2 ? ((x / 5 + y / 3) & 1 ? top - int(x % 3) : int(y % 4)) : (x / 37 & 1 ? tri : top - tri);
                        const size_t at = size_t(y) * stride[i] + size_t(x) * bytes;
                        src[i][at] = uint8_t(v);
                        if (bytes == 2) src[i][at + 1] = uint8_t(v >> 8);
                    }
                    in[i] = src[i].data();
                    out[i] = cpu[i].data();
                }
                DecodedVideoFrame f;
                std::vector<uint8_t> packet;
                f.is_wlc1_buffer = true;
                if (!wlc1::encode(h, in, stride, quality, packet) || !wlc1::unpack(packet.data(), packet.size(), f.wlc1, f.bytes, true) ||
                    !wlc1::decode(f.wlc1, f.bytes, out, stride)) { std::printf("FAIL: CPU codec\n"); return 1; }
                upload_frame(*player, f);
                for (int i = 0; i < h.planes; ++i) {
                    std::vector<uint8_t> gpu(cpu[i].size());
                    glPixelStorei(GL_PACK_ALIGNMENT, 1);
                    glBindTexture(GL_TEXTURE_2D, player->video_tex[i]);
                    glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, bytes == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE, gpu.data());
                    if (gpu != cpu[i]) {
                        ++failed;
                        std::printf("DIFF: %s %dx%d plane %d kind %d quality %d\n", av_get_pix_fmt_name(format), size.first, size.second, i, kind, quality);
                    }
                }
                ++cases;
            }
    const GLenum error = glGetError();
    std::printf("%s: %d pictures, %d planes differ, GL error %u\n", failed || error ? "FAIL" : "PASS", cases, failed, error);
    return failed || error ? 1 : 0;
}
