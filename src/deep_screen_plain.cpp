// System utan egen yta: det vanliga fönstret med 8 bitar per färg.
#include "deep_screen.h"
#include "gl_api.h"

struct DeepScreen::Impl { SDL_Window* sdl = nullptr; };
DeepScreen::DeepScreen() : impl(new Impl) {}
DeepScreen::~DeepScreen() = default;
void DeepScreen::open(SDL_Window* window) { impl->sdl = window; }
void DeepScreen::begin(int, int, int) {}
void DeepScreen::present() { SDL_GL_SwapWindow(impl->sdl); }
int DeepScreen::surface_bits() const { return 8; }
int DeepScreen::display_bits() const { return 0; }
