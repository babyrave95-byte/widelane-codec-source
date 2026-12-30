#pragma once
// Fönsterytan som bilden ritas på. Ett vanligt OpenGL-fönster har bara 8 bitar per färg, vad man än ber om.
// Här ritas i stället på en egen yta med 8, 10 eller 16 bitar (flyttal), som systemet visar utan att runda av.
// Går det inte används det vanliga fönstret.
#include <SDL.h>
#include <memory>

class DeepScreen {
public:
    DeepScreen();
    ~DeepScreen();
    void open(SDL_Window* window);           // när OpenGL-kontexten är aktiv
    void begin(int w, int h, int depth);     // rita efter detta. depth = filens bitar per färg
    void present();
    int surface_bits() const;                // bitar per färg i ytan som visas nu
    int display_bits() const;                // vad skärmen tar emot enligt systemet, 0 = okänt
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
