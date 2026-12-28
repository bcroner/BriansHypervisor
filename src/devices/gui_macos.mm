#ifdef __APPLE__
#import <Cocoa/Cocoa.h>
#include "bhv/gpu.hpp"
#include <vector>
#include <algorithm>

@interface BhvDisplayView : NSView {
@public
    bhv::VirtioGpu* gpu;
    bhv::VirtioInput* input;
    std::vector<uint32_t> pixels;
}
@end

@implementation BhvDisplayView
- (BOOL)acceptsFirstResponder { return YES; }

- (void)keyDown:(NSEvent*)event {
    if (input) input->push_key(static_cast<uint16_t>([event keyCode]), true);
}

- (void)keyUp:(NSEvent*)event {
    if (input) input->push_key(static_cast<uint16_t>([event keyCode]), false);
}

- (void)sendMouse:(NSEvent*)event btn:(uint16_t)btn val:(int32_t)val {
    if (!input || !gpu) return;
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    uint32_t x = static_cast<uint32_t>(std::clamp<double>((p.x / self.bounds.size.width) * 32767.0, 0.0, 32767.0));
    uint32_t y = static_cast<uint32_t>(std::clamp<double>(((self.bounds.size.height - p.y) / self.bounds.size.height) * 32767.0, 0.0, 32767.0));
    input->push_pointer(x, y, btn, val);
}

- (void)mouseMoved:(NSEvent*)event { [self sendMouse:event btn:0 val:0]; }
- (void)mouseDragged:(NSEvent*)event { [self sendMouse:event btn:0 val:0]; }
- (void)mouseDown:(NSEvent*)event { [self sendMouse:event btn:0x110 val:1]; }
- (void)mouseUp:(NSEvent*)event { [self sendMouse:event btn:0x110 val:0]; }

- (void)drawRect:(NSRect)dirtyRect {
    if (!gpu) return;
    gpu->copy_framebuffer(pixels);
    uint32_t w = gpu->width();
    uint32_t h = gpu->height();
    if (pixels.size() < w * h) return;

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        pixels.data(), w, h, 8, w * 4, cs,
        static_cast<uint32_t>(kCGImageAlphaNoneSkipFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Little)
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

void run_gui_window(VirtioGpu& gpu, VirtioInput* input, std::atomic<bool>& vm_running) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp finishLaunching];

        NSRect frame = NSMakeRect(0, 0, gpu.width(), gpu.height());
        NSWindow* window = [[NSWindow alloc]
            initWithContentRect:frame
            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
            backing:NSBackingStoreBuffered
            defer:NO];
        [window setTitle:@"BriansHypervisor - VirtIO-GPU Display"];
        [window setReleasedWhenClosed:NO];
        [window center];
        [window setAcceptsMouseMovedEvents:YES];

        BhvDisplayView* view = [[BhvDisplayView alloc] initWithFrame:frame];
        view->gpu = &gpu;
        view->input = input;
        [window setContentView:view];
        [window makeFirstResponder:view];
        [window orderFrontRegardless];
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
            [window displayIfNeeded];
            [NSThread sleepForTimeInterval:0.033];
        }
        vm_running.store(false);
    }
}

}
#endif
