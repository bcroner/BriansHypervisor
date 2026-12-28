#ifdef __APPLE__
#import <Cocoa/Cocoa.h>
#include "bhv/gpu.hpp"
#include <vector>

@interface BhvDisplayView : NSView {
@public
    bhv::VirtioGpu* gpu;
    std::vector<uint32_t> pixels;
}
@end

@implementation BhvDisplayView
- (void)drawRect:(NSRect)dirtyRect {
    if (!gpu) return;
    gpu->copy_framebuffer(pixels);
    uint32_t w = gpu->width();
    uint32_t h = gpu->height();
    if (pixels.size() < w * h) return;

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        pixels.data(), w, h, 8, w * 4, cs,
        kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little
    );
    if (ctx) {
        CGImageRef img = CGBitmapContextCreateImage(ctx);
        if (img) {
            CGContextRef nsCtx = [[NSGraphicsContext currentContext] CGContext];
            CGContextDrawImage(nsCtx, self.bounds, img);
            CGImageRelease(img);
        }
        CGContextRelease(ctx);
    }
    CGColorSpaceRelease(cs);
}
@end

namespace bhv {

void run_gui_window(VirtioGpu& gpu, std::atomic<bool>& vm_running) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        NSRect frame = NSMakeRect(100, 100, gpu.width(), gpu.height());
        NSWindow* window = [[NSWindow alloc]
            initWithContentRect:frame
            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
            backing:NSBackingStoreBuffered
            defer:NO];
        [window setTitle:@"BriansHypervisor - VirtIO-GPU Display"];

        BhvDisplayView* view = [[BhvDisplayView alloc] initWithFrame:frame];
        view->gpu = &gpu;
        [window setContentView:view];
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        while (vm_running.load() && [window isVisible]) {
            NSEvent* event = nil;
            while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                               untilDate:[NSDate distantPast]
                                                  inMode:NSDefaultRunLoopMode
                                                 dequeue:YES])) {
                [NSApp sendEvent:event];
            }
            [view setNeedsDisplay:YES];
            [NSThread sleepForTimeInterval:0.033];
        }
        vm_running.store(false);
    }
}

}
#endif
