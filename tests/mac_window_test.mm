// Startar WLC Player med en grå trappa i steg om 1 av 1023 och mäter på en skärmbild att varje steg syns.
// En skärm med 8 bitar visar mellanstegen som raster, därför mäts medelvärdet. Rundar spelaren till 8 bitar blir fyra steg i rad lika.
// clang++ -std=c++17 -framework Cocoa -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo tests/mac_window_test.mm -o mac-window-test
// ./mac-window-test "<WLC Player.app>/Contents/MacOS/WLC Player" <trappa.mkv> <antal steg>
#import <Cocoa/Cocoa.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
static void pump(double s) { [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:s]]; }
int main(int argc, char** argv) { @autoreleasepool {
    if (argc < 4) return 2;
    const int steps = atoi(argv[3]);
    [NSApplication sharedApplication];
    NSTask* task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@(argv[1])];
    task.arguments = @[@"--check", @"15", @(argv[2])];
    [task launchAndReturnError:nil];
    pump(5);
    __block CMSampleBufferRef got = nullptr; __block bool done = false;
    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent* c, NSError* e) {
        SCWindow* found = nil;
        for (SCWindow* w in c.windows) if (w.owningApplication.processID == task.processIdentifier && w.frame.size.height > 300) found = w;
        if (!found) { printf("Hittar inte fönstret: %s\n", e.localizedDescription.UTF8String ?: "-"); done = true; return; }
        SCStreamConfiguration* cfg = [SCStreamConfiguration new];
        cfg.width = size_t(found.frame.size.width); cfg.height = size_t(found.frame.size.height);
        cfg.pixelFormat = 'l10r'; cfg.showsCursor = NO; cfg.ignoreShadowsSingleWindow = YES;
        [SCScreenshotManager captureSampleBufferWithFilter:[[SCContentFilter alloc] initWithDesktopIndependentWindow:found] configuration:cfg
                                         completionHandler:^(CMSampleBufferRef b, NSError* e2) {
            if (b) got = (CMSampleBufferRef)CFRetain(b); else printf("%s\n", e2.localizedDescription.UTF8String);
            done = true; }];
    }];
    for (int i = 0; i < 100 && !done; ++i) pump(0.1);
    [task terminate];
    if (!got) return 1;
    CVPixelBufferRef p = CMSampleBufferGetImageBuffer(got);
    CVPixelBufferLockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
    const size_t w = CVPixelBufferGetWidth(p), h = CVPixelBufferGetHeight(p), row = CVPixelBufferGetBytesPerRow(p);
    const char* base = (const char*)CVPixelBufferGetBaseAddress(p);
    std::vector<double> mean;
    for (int i = 0; i < steps; ++i) {
        double sum = 0; size_t n = 0;
        for (size_t y = h * 2 / 5; y < h * 3 / 5; ++y)
            for (size_t x = (i * w + w / 4) / steps; x < (i * w + w * 3 / 4) / steps; ++x, ++n) sum += (((const uint32_t*)(base + y * row))[x] >> 10) & 1023;
        mean.push_back(sum / n);
        printf("%.2f ", mean.back());
    }
    int flat = 0;
    for (int i = 1; i < steps; ++i) flat += mean[i] - mean[i - 1] < 0.3;
    printf("\nBild %zux%zu, %d av %d steg syns inte\n", w, h, flat, steps - 1);
    return flat ? 1 : 0;
} }
