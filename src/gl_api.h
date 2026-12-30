#pragma once
// OpenGL 3.2 på alla system. macOS har allt i systemet. På Windows hämtas funktionerna nyare än 1.1 från grafikdrivrutinen.
#include <SDL.h>
#if defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
static inline bool load_gl() { return true; }
#else
#include <SDL_opengl.h>
#include <SDL_opengl_glext.h>
#define glActiveTexture wlc_glActiveTexture // SDL deklarerar redan just den här som vanlig funktion
#define WLC_GL_FUNCTIONS(X) \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture) X(PFNGLATTACHSHADERPROC, glAttachShader) \
    X(PFNGLBINDBUFFERPROC, glBindBuffer) X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) \
    X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) X(PFNGLBUFFERDATAPROC, glBufferData) \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus) X(PFNGLCOMPILESHADERPROC, glCompileShader) X(PFNGLCREATEPROGRAMPROC, glCreateProgram) \
    X(PFNGLCREATESHADERPROC, glCreateShader) X(PFNGLDELETEBUFFERSPROC, glDeleteBuffers) \
    X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers) X(PFNGLDELETEPROGRAMPROC, glDeleteProgram) \
    X(PFNGLDELETESHADERPROC, glDeleteShader) X(PFNGLDELETEVERTEXARRAYSPROC, glDeleteVertexArrays) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D) \
    X(PFNGLGENBUFFERSPROC, glGenBuffers) X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) \
    X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) X(PFNGLGETATTRIBLOCATIONPROC, glGetAttribLocation) \
    X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) X(PFNGLGETSHADERIVPROC, glGetShaderiv) \
    X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) X(PFNGLLINKPROGRAMPROC, glLinkProgram) \
    X(PFNGLMAPBUFFERRANGEPROC, glMapBufferRange) X(PFNGLSHADERSOURCEPROC, glShaderSource) \
    X(PFNGLTEXBUFFERPROC, glTexBuffer) X(PFNGLUNIFORM1FPROC, glUniform1f) X(PFNGLUNIFORM1IPROC, glUniform1i) \
    X(PFNGLUNIFORM2FPROC, glUniform2f) X(PFNGLUNIFORM4FPROC, glUniform4f) X(PFNGLUNMAPBUFFERPROC, glUnmapBuffer) \
    X(PFNGLUSEPROGRAMPROC, glUseProgram) X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer)
#define X(type, name) static type name = nullptr;
WLC_GL_FUNCTIONS(X)
#undef X
// Anropas när OpenGL-kontexten är aktiv. false = drivrutinen saknar OpenGL 3.2.
static inline bool load_gl() { // static: annars delar källfilerna på en kopia, som bara fyller i den enas pekare
    bool ok = true;
#define X(type, name) ok = (name = reinterpret_cast<type>(SDL_GL_GetProcAddress(#name))) != nullptr && ok;
    WLC_GL_FUNCTIONS(X)
#undef X
    return ok;
}
#endif

#if defined(_WIN32)
// Bärbara datorer med två grafikkort ska använda det snabba.
#define WLC_USE_FAST_GPU extern "C" { \
    __declspec(dllexport) unsigned long NvOptimusEnablement = 1; \
    __declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1; }
#else
#define WLC_USE_FAST_GPU
#endif
