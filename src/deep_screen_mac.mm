// Mac: OpenGL ritar i IOSurface-ytor som ett Core Animation-lager visar.
// Mätt i december 2026: NSOpenGLContext rundar till 8 bitar även med flyttalsformat, men ett lager med IOSurface gör det inte.
#include "deep_screen.h"
#include "gl_api.h"
#include <SDL_syswm.h>
#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>
#import <OpenGL/CGLIOSurface.h>
#import <OpenGL/OpenGL.h>
#import <QuartzCore/QuartzCore.h>
#include <unistd.h>

// Ligger ovanpå SDL:s vy, men låter mus och släppta filer gå till den.
@interface WLCPictureView : NSView
@end
@implementation WLCPictureView
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)isOpaque { return YES; }
@end

namespace {
struct Surface { IOSurfaceRef io = nullptr; GLuint tex = 0, fbo = 0; };
struct Kind { uint32_t code; int bytes, bits; GLenum internal, format, type; };
constexpr Kind KINDS[3] = {
    {'BGRA', 4, 8, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV},
    {'l10r', 4, 10, GL_RGB10_A2, GL_BGRA, GL_UNSIGNED_INT_2_10_10_10_REV},
    {'RGhA', 8, 16, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT},
};
}

struct DeepScreen::Impl {
    SDL_Window* sdl = nullptr;
    NSWindow* window = nil;
    WLCPictureView* view = nil;
    CALayer* layer = nil;
    Surface pool[3];
    int w = 0, h = 0, current = 0;
    const Kind* kind = nullptr;

    void drop() {
        for (auto& s : pool) {
            if (s.fbo) glDeleteFramebuffers(1, &s.fbo);
            if (s.tex) glDeleteTextures(1, &s.tex);
            if (s.io) CFRelease(s.io);
            s = Surface{};
        }
    }
    bool make(int width, int height, const Kind& k) {
        drop();
        w = width; h = height; kind = &k; current = 0;
        CFTypeRef colors = window.colorSpace.CGColorSpace ? CGColorSpaceCopyPropertyList(window.colorSpace.CGColorSpace) : nullptr;
        bool ok = true;
        for (auto& s : pool) {
            const size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, size_t(w) * k.bytes);
            NSDictionary* about = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h), (id)kIOSurfaceBytesPerElement: @(k.bytes),
                                    (id)kIOSurfaceBytesPerRow: @(row), (id)kIOSurfacePixelFormat: @(k.code)};
            s.io = IOSurfaceCreate((CFDictionaryRef)about);
            if (!s.io) { ok = false; break; }
            if (colors) IOSurfaceSetValue(s.io, kIOSurfaceColorSpace, colors); // samma färger som i ett vanligt fönster
            glGenTextures(1, &s.tex);
            glBindTexture(GL_TEXTURE_RECTANGLE, s.tex);
            const CGLError e = CGLTexImageIOSurface2D(CGLGetCurrentContext(), GL_TEXTURE_RECTANGLE, k.internal, w, h, k.format, k.type, s.io, 0);
            glGenFramebuffers(1, &s.fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_RECTANGLE, s.tex, 0);
            if (e != kCGLNoError || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { ok = false; break; }
        }
        glBindTexture(GL_TEXTURE_RECTANGLE, 0);
        if (colors) CFRelease(colors);
        if (!ok) drop();
        return ok;
    }
    void close() {
        if (!view) return;
        drop();
        [view removeFromSuperview];
        [view release];
        view = nil; layer = nil;
    }
};

DeepScreen::DeepScreen() : impl(new Impl) {}
DeepScreen::~DeepScreen() { impl->close(); }

void DeepScreen::open(SDL_Window* sdl) {
    impl->sdl = sdl;
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(sdl, &info) || info.subsystem != SDL_SYSWM_COCOA) return;
    @autoreleasepool {
        impl->window = info.info.cocoa.window;
        NSView* parent = impl->window.contentView;
        impl->view = [[WLCPictureView alloc] initWithFrame:parent.bounds];
        impl->view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        CALayer* root = [CALayer layer];
        root.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        impl->layer = [CALayer layer];
        impl->layer.opaque = YES;
        impl->layer.transform = CATransform3DMakeScale(1, -1, 1); // OpenGL har första raden längst ner
        impl->layer.magnificationFilter = kCAFilterNearest;
        impl->layer.minificationFilter = kCAFilterNearest;
        [root addSublayer:impl->layer];
        impl->view.layer = root;
        impl->view.wantsLayer = YES;
        [parent addSubview:impl->view];
    }
}

void DeepScreen::begin(int w, int h, int depth) {
    if (!impl->view || w <= 0 || h <= 0) { glBindFramebuffer(GL_FRAMEBUFFER, 0); return; }
    // 8-bitars filer visas i 8 bitar som förut. 12 bitar ryms bara i flyttal.
    const Kind& k = KINDS[depth <= 8 ? 0 : depth == 10 ? 1 : 2];
    if (impl->w != w || impl->h != h || impl->kind != &k || !impl->pool[0].io) {
        if (!impl->make(w, h, k)) { impl->close(); glBindFramebuffer(GL_FRAMEBUFFER, 0); return; }
    }
    // Vänta in en yta som skärmen är klar med, högst 50 ms.
    int next = -1;
    for (int turn = 0; turn < 50 && next < 0; ++turn) {
        for (int i = 1; i <= 2 && next < 0; ++i) {
            const int c = (impl->current + i) % 3;
            if (!IOSurfaceIsInUse(impl->pool[c].io)) next = c;
        }
        if (next < 0) usleep(1000);
    }
    impl->current = next < 0 ? (impl->current + 1) % 3 : next;
    glBindFramebuffer(GL_FRAMEBUFFER, impl->pool[impl->current].fbo);
}

void DeepScreen::present() {
    if (!impl->view) { SDL_GL_SwapWindow(impl->sdl); return; }
    if (!impl->pool[0].io) return;
    glFlush();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    @autoreleasepool {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        const CGRect r = impl->view.bounds;
        impl->layer.bounds = CGRectMake(0, 0, r.size.width, r.size.height);
        impl->layer.position = CGPointMake(r.size.width / 2, r.size.height / 2);
        impl->layer.contents = (id)impl->pool[impl->current].io;
        [CATransaction commit];
        [CATransaction flush];
    }
}

int DeepScreen::surface_bits() const { return impl->view && impl->kind ? impl->kind->bits : 8; }
int DeepScreen::display_bits() const {
    // macOS svarar 8 även för skärmar som visar mer (provat på en Liquid Retina XDR), så 8 räknas som okänt.
    NSScreen* s = impl->window.screen;
    const int bits = s ? int(NSBitsPerSampleFromDepth(s.depth)) : 0;
    return bits > 8 ? bits : 0;
}
