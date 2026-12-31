#ifdef __APPLE__
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include "bhv/gpu.hpp"
#include <vector>
#include <algorithm>

namespace bhv {

// macOS virtual key code -> Linux evdev key code (0: no equivalent).
static uint16_t mac_to_evdev(unsigned short key) {
    static const uint8_t map[128] = {
        /* 00 */ 30, 31, 32, 33, 35, 34, 44, 45, 46, 47, 86, 48, 16, 17, 18, 19,
        /* 10 */ 21, 20, 2, 3, 4, 5, 7, 6, 13, 10, 8, 12, 9, 11, 27, 24,
        /* 20 */ 22, 26, 23, 25, 28, 38, 36, 40, 37, 39, 43, 51, 53, 49, 50, 52,
        /* 30 */ 15, 57, 41, 14, 0, 1, 126, 125, 42, 58, 56, 29, 54, 100, 97, 0,
        /* 40 */ 0, 83, 0, 55, 0, 78, 0, 69, 0, 0, 0, 98, 96, 0, 74, 0,
        /* 50 */ 0, 117, 82, 79, 80, 81, 75, 76, 77, 71, 0, 72, 73, 0, 0, 0,
        /* 60 */ 63, 64, 65, 61, 66, 67, 0, 87, 0, 99, 0, 70, 0, 68, 0, 88,
        /* 70 */ 0, 119, 110, 102, 104, 111, 62, 107, 60, 109, 59, 105, 106, 108, 103, 0,
    };
    return key < 128 ? map[key] : 0;
}

}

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

- (void)sendKey:(unsigned short)keyCode down:(BOOL)down {
    uint16_t code = bhv::mac_to_evdev(keyCode);
    if (input && code) input->push_key(code, down);
}

- (void)keyDown:(NSEvent*)event {
    if (![event isARepeat]) [self sendKey:[event keyCode] down:YES];   // the guest does its own autorepeat
}

- (void)keyUp:(NSEvent*)event { [self sendKey:[event keyCode] down:NO]; }

// Modifiers arrive as state changes rather than key presses.
- (void)flagsChanged:(NSEvent*)event {
    NSEventModifierFlags f = [event modifierFlags];
    BOOL down = NO;
    switch ([event keyCode]) {
        case 0x38: down = (f & 0x0002) != 0; break;   // NX_DEVICELSHIFTKEYMASK
        case 0x3C: down = (f & 0x0004) != 0; break;   // right shift
        case 0x3B: down = (f & 0x0001) != 0; break;   // left control
        case 0x3E: down = (f & 0x2000) != 0; break;   // right control
        case 0x3A: down = (f & 0x0020) != 0; break;   // left option
        case 0x3D: down = (f & 0x0040) != 0; break;   // right option
        case 0x37: down = (f & 0x0008) != 0; break;   // left command
        case 0x36: down = (f & 0x0010) != 0; break;   // right command
        case 0x39:                                    // caps lock only reports toggles
            [self sendKey:0x39 down:YES];
            [self sendKey:0x39 down:NO];
            return;
        default: return;
    }
    [self sendKey:[event keyCode] down:down];
}

- (void)sendMouse:(NSEvent*)event btn:(uint16_t)btn down:(BOOL)down {
    if (!input || !gpu) return;
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    uint32_t x = static_cast<uint32_t>(std::clamp<double>((p.x / self.bounds.size.width) * 32767.0, 0.0, 32767.0));
    uint32_t y = static_cast<uint32_t>(std::clamp<double>(((self.bounds.size.height - p.y) / self.bounds.size.height) * 32767.0, 0.0, 32767.0));
    input->push_pointer(x, y, btn, down);
}

- (void)mouseMoved:(NSEvent*)event { [self sendMouse:event btn:0 down:NO]; }
- (void)mouseDragged:(NSEvent*)event { [self sendMouse:event btn:0 down:NO]; }
- (void)mouseDown:(NSEvent*)event { [self sendMouse:event btn:0x110 down:YES]; }
- (void)mouseUp:(NSEvent*)event { [self sendMouse:event btn:0x110 down:NO]; }
- (void)rightMouseDragged:(NSEvent*)event { [self sendMouse:event btn:0 down:NO]; }
- (void)rightMouseDown:(NSEvent*)event { [self sendMouse:event btn:0x111 down:YES]; }
- (void)rightMouseUp:(NSEvent*)event { [self sendMouse:event btn:0x111 down:NO]; }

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
        BOOL closed = ![strongSelf.window isVisible] && ![strongSelf.window isMiniaturized] && ![NSApp isHidden];
        if (!strongSelf || !strongSelf.vmRunning->load() || closed) {
            [t invalidate];
            // Leave the event loop instead of terminating the process, so that main()
            // can restore the terminal, write the screenshot and return an exit code.
            [NSApp stop:nil];
            [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                location:NSZeroPoint modifierFlags:0 timestamp:0
                                            windowNumber:0 context:nil subtype:0 data1:0 data2:0]
                     atStart:YES];
            return;
        }
        [strongSelf.view refreshFrame];
    }];
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
    (void)sender;
    // Cmd-Q: shut down through the normal path (the timer notices within a frame).
    [self.window close];
    return NSTerminateCancel;
}
@end

namespace bhv {

bool run_gui_window(VirtioGpu& gpu, VirtioInput* input, std::atomic<bool>& vm_running) {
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

        // Give Cmd-Q a menu to live in.
        NSMenu* bar = [[NSMenu alloc] init];
        NSMenuItem* item = [[NSMenuItem alloc] init];
        [bar addItem:item];
        NSMenu* menu = [[NSMenu alloc] init];
        [menu addItemWithTitle:@"Quit BriansHypervisor" action:@selector(terminate:) keyEquivalent:@"q"];
        [item setSubmenu:menu];
        [NSApp setMainMenu:bar];

        [NSApp run];
        [window orderOut:nil];
    }
    return true;
}

}
#endif
