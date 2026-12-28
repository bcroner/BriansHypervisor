#ifdef __APPLE__
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include "bhv/gpu.hpp"
#include <vector>
#include <algorithm>

@interface BhvDisplayView : NSView {
@public
    bhv::VirtioGpu* gpu;
    bhv::VirtioInput* input;
    std::vector<uint32_t>* pixels;
}
- (void)refreshFrame;
@end

@implementation BhvDisplayView
- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        pixels = new std::vector<uint32_t>();
        self.wantsLayer = YES;
        self.layer.magnificationFilter = kCAFilterNearest;
    }
    return self;
}

- (void)dealloc {
    delete pixels;
    pixels = nullptr;
}

- (BOOL)acceptsFirstResponder { return YES; }

- (void)keyDown:(NSEvent*)event {
    if (input) {
        NSString* chars = [event characters];
        uint8_t ascii = ([chars length] > 0) ? static_cast<uint8_t>([chars characterAtIndex:0] & 0x7F) : 0;
        input->push_key(static_cast<uint16_t>([event keyCode]), true, ascii);
    }
}

- (void)keyUp:(NSEvent*)event {
    if (input) input->push_key(static_cast<uint16_t>([event keyCode]), false, 0);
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

- (void)refreshFrame {
    if (!gpu || !pixels) return;
    gpu->copy_framebuffer(*pixels);
    uint32_t w = gpu->width();
    uint32_t h = gpu->height();
    if (pixels->size() < static_cast<size_t>(w) * h) return;

    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(
        pixels->data(), w, h, 8, w * 4, cs,
        static_cast<uint32_t>(kCGImageAlphaNoneSkipFirst) | static_cast<uint32_t>(kCGBitmapByteOrder32Little)
    );
    if (ctx) {
        CGImageRef img = CGBitmapContextCreateImage(ctx);
        if (img) {
            self.layer.contents = (__bridge id)img;
            CGImageRelease(img);
        }
        CGContextRelease(ctx);
    }
    CGColorSpaceRelease(cs);
}
@end

@interface BhvAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (nonatomic, strong) NSWindow* window;
@property (nonatomic, strong) BhvDisplayView* view;
@property (nonatomic, strong) NSTimer* timer;
@property (nonatomic, assign) std::atomic<bool>* vmRunning;
@end

@implementation BhvAppDelegate
- (void)applicationDidFinishLaunching:(NSNotification*)notification {
    (void)notification;
    [self.view refreshFrame];
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [[NSRunningApplication currentApplication] activateWithOptions:NSApplicationActivateAllWindows];

    __weak BhvAppDelegate* weakSelf = self;
    self.timer = [NSTimer scheduledTimerWithTimeInterval:0.033
                                                 repeats:YES
                                                   block:^(NSTimer* t) {
        BhvAppDelegate* strongSelf = weakSelf;
        if (!strongSelf || !strongSelf.vmRunning->load() || ![strongSelf.window isVisible]) {
            if (strongSelf && strongSelf.vmRunning) strongSelf.vmRunning->store(false);
            [t invalidate];
            [NSApp terminate:nil];
            return;
        }
        [strongSelf.view refreshFrame];
    }];
}

- (void)windowWillClose:(NSNotification*)notification {
    (void)notification;
    if (self.vmRunning) self.vmRunning->store(false);
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    if (self.vmRunning) self.vmRunning->store(false);
    return NSTerminateNow;
}
@end

namespace bhv {

void run_gui_window(VirtioGpu& gpu, VirtioInput* input, std::atomic<bool>& vm_running) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        NSRect frame = NSMakeRect(0, 0, gpu.width(), gpu.height());
        NSWindow* window = [[NSWindow alloc]
            initWithContentRect:frame
            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable)
            backing:NSBackingStoreBuffered
            defer:NO];
        [window setTitle:@"BriansHypervisor - VirtIO-GPU Display"];
        [window setReleasedWhenClosed:NO];
        [window setAcceptsMouseMovedEvents:YES];

        BhvDisplayView* view = [[BhvDisplayView alloc] initWithFrame:frame];
        view->gpu = &gpu;
        view->input = input;
        [window setContentView:view];
        [window makeFirstResponder:view];

        BhvAppDelegate* delegate = [[BhvAppDelegate alloc] init];
        delegate.window = window;
        delegate.view = view;
        delegate.vmRunning = &vm_running;
        [window setDelegate:delegate];
        [NSApp setDelegate:delegate];

        [NSApp run];
    }
}

}
#endif
