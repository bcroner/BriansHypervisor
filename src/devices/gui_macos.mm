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

        NSRect frame = NSMakeRect(120, 120, gpu.width(), gpu.height());
        NSWindow* window = [[NSWindow alloc]
            initWithContentRect:frame
            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
            backing:NSBackingStoreBuffered
            defer:NO];
        [window setTitle:@"BriansHypervisor - VirtIO-GPU Display"];
        [window setReleasedWhenClosed:NO];
        [window setAcceptsMouseMovedEvents:YES];

        BhvDisplayView* view = [[BhvDisplayView alloc] initWithFrame:NSMakeRect(0, 0, gpu.width(), gpu.height())];
        view->gpu = &gpu;
        view->input = input;
        [window setContentView:view];
        [window makeFirstResponder:view];
        [window center];
        [window makeKeyAndOrderFront:nil];
        [window orderFrontRegardless];
        [[NSRunningApplication currentApplication] activateWithOptions:NSApplicationActivateAllWindows];

        while (vm_running.load() && [window isVisible]) {
            NSDate* until = [NSDate dateWithTimeIntervalSinceNow:0.016];
            NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                                untilDate:until
                                                   inMode:NSDefaultRunLoopMode
                                                  dequeue:YES];
            if (event) {
                [NSApp sendEvent:event];
                [NSApp updateWindows];
            }
            [view setNeedsDisplay:YES];
        }
        vm_running.store(false);
    }
}

}
#endif
