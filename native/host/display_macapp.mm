// AppKit implementation of host::Display for the Mac app build (apprt/mac, CMake IOS_USER_HOST_APP=ON).
// Like display_ios.mm: the app makes the screen view with purplish_make_screen_view() on the main thread and puts it
// in its SwiftUI window; Display::create() binds to it from the emulator thread. run() blocks the emulator thread
// (the app owns the AppKit loop). Mouse = one finger; Option-drag = two-finger pinch mirrored around the centre,
// Option+Shift-drag = two-finger pan (as display.mm). Headless mode never touches AppKit.
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

#include "display.h"
#include "hid/gps.h"
#import "upscale.h"

namespace host { class DisplayImpl; }

@interface IUScreenView : NSView
@end

static IUScreenView* g_view = nil;
static PUUpscaler* g_up = nil;   // Metal upscaler over the view (nil: layer.contents path)
extern "C" __attribute__((weak)) void purplish_on_first_frame(void);   // app hook (apprt/mac), optional

extern "C" NSView* purplish_make_screen_view(void) {
    if (!g_view) {
        g_view = [[IUScreenView alloc] initWithFrame:NSMakeRect(0, 0, 320, 480)];
        g_view.wantsLayer = YES;
        g_view.layer.backgroundColor = NSColor.blackColor.CGColor;
        g_view.layer.contentsGravity = kCAGravityResizeAspect;
        g_view.layer.magnificationFilter = kCAFilterLinear;
        g_view.layer.minificationFilter = kCAFilterTrilinear;
        if ((g_up = [PUUpscaler make])) [g_view.layer addSublayer:g_up.layer];
    }
    return g_view;
}

// false while the 3D phone shows the screen (purplish_set_screen_shown): the hidden 2D view is not drawn, which keeps
// that work off the main thread (touch input). File scope: the UI may set it before the display exists.
static std::atomic<bool> g_screenShown{true};

namespace host {

class DisplayImpl final : public Display {
public:
    int w, h;
    DisplayCallbacks cb;
    bool headless;
    std::mutex mu;
    std::vector<uint32_t> frame;
    std::atomic<uint64_t> frames{0}, shown{0};
    std::atomic<bool> lit{false};   // a frame with any visible pixel has been presented (boot logo comes off)
    std::atomic<bool> updatePending{false};
    // Mouse -> touches (main thread only)
    bool mouseDown = false;
    int fingers = 1;
    bool pan = false;
    int panDx = 0, panDy = 0;

    DisplayImpl(int ww, int hh, DisplayCallbacks c, bool hl)
        : w(ww), h(hh), cb(std::move(c)), headless(hl), frame((size_t)ww * hh, 0xff000000u) {}

    // The 3D phone: the latest frame into a BGRA texture of the frame's size, only if newer than *serial.
    bool copyToTexture(id<MTLTexture> t, uint64_t* serial) {
        uint64_t f = frames.load(std::memory_order_acquire);
        if (f == *serial) return false;
        std::lock_guard<std::mutex> lk(mu);
        if ((int)t.width != w || (int)t.height != h) return false;
        [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:frame.data() bytesPerRow:(NSUInteger)w * 4];
        *serial = f;
        return true;
    }

    CGImageRef makeImage() {
        std::lock_guard<std::mutex> lk(mu);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CFDataRef data = CFDataCreate(nullptr, (const UInt8*)frame.data(), (CFIndex)frame.size() * 4);
        CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
        CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs,
                                       kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, dp, nullptr, false,
                                       kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        CFRelease(data);
        CGColorSpaceRelease(cs);
        return img;
    }

    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int y = 0; y < h; y++) memcpy(&frame[(size_t)y * w], px + (size_t)y * stride, (size_t)w * 4);
            if (!lit.load(std::memory_order_relaxed))
                for (uint32_t p : frame)
                    if (p & 0x00f0f0f0u) { lit.store(true, std::memory_order_relaxed); break; }
        }
        if (frames++ == 0 && purplish_on_first_frame) purplish_on_first_frame();
        schedule();
    }

    // Draws `frame` on the 2D view on the main thread (coalesced: one pending update at a time).
    void schedule() {
        if (headless || !g_screenShown.load(std::memory_order_relaxed) || updatePending.exchange(true)) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            updatePending = false;
            if (!g_view) return;
            if (g_up) {
                std::lock_guard<std::mutex> lk(mu);
                if (![g_up draw:frame.data() width:w height:h]) return;
            } else {
                CGImageRef img = makeImage();
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                g_view.layer.contents = (__bridge id)img;
                [CATransaction commit];
                CGImageRelease(img);
            }
            shown++;
        });
    }

    // Frame copy here; PNG encoding on a serial utility queue (the caller also drives script input).
    bool savePNG(const std::string& path) override {
        CGImageRef img = makeImage();
        static dispatch_queue_t q = dispatch_queue_create("com.olliemunday.purplish.png",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        std::string p = path;
        dispatch_async(q, ^{
            CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)p.c_str(), (CFIndex)p.size(), false);
            CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr);
            if (d) {
                CGImageDestinationAddImage(d, img, nullptr);
                CGImageDestinationFinalize(d);
                CFRelease(d);
            }
            CFRelease(url);
            CGImageRelease(img);
        });
        return true;
    }

    // View point -> screen pixel, through the aspect-fit letterbox. False if outside the picture.
    bool toPixel(NSPoint p, int& x, int& y) {
        NSRect b = g_view.bounds;
        double s = std::min(b.size.width / w, b.size.height / h);
        double ox = (b.size.width - w * s) / 2, oy = (b.size.height - h * s) / 2;
        double fx = (p.x - ox) / s, fy = h - (p.y - oy) / s;   // AppKit y is up
        bool inside = fx >= 0 && fy >= 0 && fx < w && fy < h;
        x = (int)std::clamp(fx, 0.0, (double)w - 1);
        y = (int)std::clamp(fy, 0.0, (double)h - 1);
        return inside;
    }

    void mouse(NSEvent* e, TouchPhase ph) {
        int x, y;
        bool inside = toPixel([g_view convertPoint:e.locationInWindow fromView:nil], x, y);
        if (ph == TouchPhase::Began) {
            if (!inside) return;
            mouseDown = true;
            NSEventModifierFlags m = e.modifierFlags;
            fingers = (m & NSEventModifierFlagOption) ? 2 : 1;
            pan = fingers == 2 && (m & NSEventModifierFlagShift);
            panDx = std::clamp(w / 4, 1, w - 1);   // pan: second finger a quarter screen to the side
            if (x + panDx >= w) panDx = -panDx;
            panDy = 0;
        } else if (!mouseDown) {
            return;
        }
        if (ph == TouchPhase::Ended) mouseDown = false;
        std::vector<TouchPoint> pts{{0, ph, x, y}};
        if (fingers == 2) {
            int x1 = pan ? x + panDx : w - 1 - x, y1 = pan ? y + panDy : h - 1 - y;
            pts.push_back({1, ph, std::clamp(x1, 0, w - 1), std::clamp(y1, 0, h - 1)});
        }
        if (cb.touches) cb.touches(pts);
        else if (cb.touch) cb.touch(ph, x, y);
    }

    // The app owns the AppKit loop; run() parks the emulator thread until quit().
    std::mutex runMu;
    std::condition_variable runCv;
    bool quitting = false;
    void run() override {
        std::unique_lock<std::mutex> lk(runMu);
        runCv.wait(lk, [&] { return quitting; });
    }
    void quit() override {
        { std::lock_guard<std::mutex> lk(runMu); quitting = true; }
        runCv.notify_all();
    }
    uint64_t framesPresented() const override { return frames; }
    uint64_t framesShown() const override { return shown; }
};

static DisplayImpl* g_display = nullptr;

// MacBook battery -> guest IOPMPowerSource (status bar level and charging bolt), as the iPhone app's UIDevice feed
// (display_ios.mm). A Mac with no internal battery sends nothing: the guest keeps its full, plugged-in battery.
static void battery_update(void*) {
    static dispatch_queue_t bq = dispatch_queue_create("purplish.battery", DISPATCH_QUEUE_SERIAL);
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return;
    CFArrayRef list = IOPSCopyPowerSourcesList(info);
    for (CFIndex i = 0, n = list ? CFArrayGetCount(list) : 0; i < n; i++) {
        CFDictionaryRef ps = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
        if (!ps) continue;
        CFStringRef type = (CFStringRef)CFDictionaryGetValue(ps, CFSTR(kIOPSTypeKey));
        if (!type || CFStringCompare(type, CFSTR(kIOPSInternalBatteryType), 0) != kCFCompareEqualTo) continue;
        int cur = 0, max = 0;
        CFNumberRef c = (CFNumberRef)CFDictionaryGetValue(ps, CFSTR(kIOPSCurrentCapacityKey));
        CFNumberRef m = (CFNumberRef)CFDictionaryGetValue(ps, CFSTR(kIOPSMaxCapacityKey));
        if (!c || !m || !CFNumberGetValue(c, kCFNumberIntType, &cur) || !CFNumberGetValue(m, kCFNumberIntType, &max) || max <= 0) break;
        int pct = std::clamp((int)lround(cur * 100.0 / max), 0, 100);
        CFStringRef st = (CFStringRef)CFDictionaryGetValue(ps, CFSTR(kIOPSPowerSourceStateKey));
        bool external = st && CFStringCompare(st, CFSTR(kIOPSACPowerValue), 0) == kCFCompareEqualTo;
        CFBooleanRef ch = (CFBooleanRef)CFDictionaryGetValue(ps, CFSTR(kIOPSIsChargingKey));
        bool charging = ch && CFBooleanGetValue(ch) && pct < 100;
        static bool logged;
        if (!logged) { logged = true; fprintf(stderr, "[host] battery: %d%%%s%s\n", pct, charging ? " charging" : "", external ? " on AC" : ""); }
        dispatch_async(bq, ^{   // takes the kernel IPC lock
            if (g_display && g_display->cb.battery) g_display->cb.battery(pct, charging, external);
        });
        break;
    }
    if (list) CFRelease(list);
    CFRelease(info);
}
static void start_battery() {
    dispatch_async(dispatch_get_main_queue(), ^{
        static bool once;
        if (once) return;
        once = true;
        if (CFRunLoopSourceRef src = IOPSNotificationCreateRunLoopSource(battery_update, nullptr)) {
            CFRunLoopAddSource(CFRunLoopGetMain(), src, kCFRunLoopDefaultMode);
            CFRelease(src);
        }
        battery_update(nullptr);
    });
}

std::unique_ptr<Display> Display::create(int width, int height, const std::string&, DisplayCallbacks cb, bool headless) {
    auto d = std::make_unique<DisplayImpl>(width, height, std::move(cb), headless);
    if (!headless) g_display = d.get();
    if (!headless) gps::set_host_start(start_location);   // host CoreLocation for the guest's GPS (host/location.mm)
    if (!headless && d->cb.battery) start_battery();
    return d;
}

}  // namespace host

@implementation IUScreenView
- (void)upscaleResize {
    if (g_up) [g_up setSize:self.bounds.size scale:self.window ? self.window.backingScaleFactor : 2.0];
}
- (void)layout { [super layout]; [self upscaleResize]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self upscaleResize]; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
// The whole view is the touch screen: a fingertip-sized circle pointer (same look as ui/Sources TouchCursor).
// Pressed: shrinks a little and fills in, with a short linear transition both ways (as ui/Sources TouchCursor).
static constexpr int kTouchSteps = 8;
static NSCursor* touch_frame(int i) {
    static NSCursor* frames[kTouchSteps + 1];
    if (!frames[i]) {
        CGFloat k = (CGFloat)i / kTouchSteps, d = 30, inset = 2 + 3 * k;   // same image size: hot spot stays centred
        NSImage* img = [NSImage imageWithSize:NSMakeSize(d, d) flipped:NO drawingHandler:^BOOL(NSRect r) {
            NSBezierPath* c = [NSBezierPath bezierPathWithOvalInRect:NSInsetRect(r, inset, inset)];
            [[NSColor colorWithWhite:1 alpha:0.22 + 0.33 * k] setFill]; [c fill];
            [[NSColor colorWithWhite:0 alpha:0.45] setStroke]; c.lineWidth = 3; [c stroke];
            [[NSColor colorWithWhite:1 alpha:0.95] setStroke]; c.lineWidth = 1.5; [c stroke];
            return YES;
        }];
        frames[i] = [[NSCursor alloc] initWithImage:img hotSpot:NSMakePoint(d / 2, d / 2)];
    }
    return frames[i];
}
static double g_touch_level = 0, g_touch_target = 0;
static NSTimer* g_touch_timer;
static NSCursor* touch_cursor_now() { return touch_frame((int)lround(g_touch_level * kTouchSteps)); }
static void touch_press(bool down, bool over) {
    g_touch_target = down ? 1 : 0;
    if (!over) { g_touch_level = 0; [g_touch_timer invalidate]; g_touch_timer = nil; [NSCursor.arrowCursor set]; return; }
    [touch_cursor_now() set];
    if (g_touch_timer) return;
    const double dt = 1.0 / 120, step = dt / 0.12;
    g_touch_timer = [NSTimer timerWithTimeInterval:dt repeats:YES block:^(NSTimer* t) {
        g_touch_level = g_touch_target > g_touch_level ? std::min(g_touch_target, g_touch_level + step)
                                                       : std::max(g_touch_target, g_touch_level - step);
        [touch_cursor_now() set];
        if (g_touch_level == g_touch_target) { [t invalidate]; g_touch_timer = nil; }
    }];
    [NSRunLoop.mainRunLoop addTimer:g_touch_timer forMode:NSRunLoopCommonModes];   // runs while the mouse is held
}
- (void)resetCursorRects { [self addCursorRect:self.bounds cursor:touch_frame(0)]; }
- (void)mouseDown:(NSEvent*)e {
    touch_press(true, true);
    if (host::g_display) host::g_display->mouse(e, host::TouchPhase::Began);
}
- (void)mouseDragged:(NSEvent*)e {
    [touch_cursor_now() set];
    if (host::g_display) host::g_display->mouse(e, host::TouchPhase::Moved);
}
- (void)mouseUp:(NSEvent*)e {
    if (host::g_display) host::g_display->mouse(e, host::TouchPhase::Ended);
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    touch_press(false, NSPointInRect(p, self.bounds));
}
@end

// Hardware buttons from the app's drawn phone and menus: 0 Home, 1 Power, 2 Volume up, 3 Volume down,
// 4 ring/silent switch (down = true: ring, false: silent).
extern "C" void purplish_button(int b, bool down) {
    if (host::g_display && host::g_display->cb.button) host::g_display->cb.button((host::Button)b, down);
}
// Mac rotation (the 3D phone turned to landscape): gravity in the device frame, g. Sent over and over while iOS runs
// (backboardd turns the screen only after a run of samples at its ReportInterval).
extern "C" void purplish_motion(float ax, float ay, float az) {
    if (!host::g_display || !host::g_display->cb.motion) return;
    host::MotionSample m;
    m.hasAccel = true;
    m.ax = ax; m.ay = ay; m.az = az;
    host::g_display->cb.motion(m);
}
extern "C" uint64_t purplish_frames_presented(void) { return host::g_display ? host::g_display->framesPresented() : 0; }
// Show FPS: guest GL frames presented (gles/src/host.cpp; 0 without the GL host).
extern "C" uint64_t gles_present_frames;
extern "C" uint64_t purplish_gl_frames(void) { return __atomic_load_n(&gles_present_frames, __ATOMIC_RELAXED); }
extern "C" void purplish_frame_unlit(void) {   // warm reboot: the boot logo covers the screen again until a lit frame
    if (host::g_display) host::g_display->lit.store(false, std::memory_order_relaxed);
}
extern "C" bool purplish_frame_lit(void) {
    return host::g_display && host::g_display->lit.load(std::memory_order_relaxed);
}
// Synthetic one-finger touch in screen pixels (tests / scripted UI checks from the app): phase 0 began, 1 moved, 2 ended.
extern "C" void purplish_touch(int phase, int x, int y) {
    if (!host::g_display) return;
    std::vector<host::TouchPoint> pts{{0, (host::TouchPhase)phase, x, y}};
    if (host::g_display->cb.touches) host::g_display->cb.touches(pts);
    else if (host::g_display->cb.touch) host::g_display->cb.touch((host::TouchPhase)phase, x, y);
}
// Screenshot of the latest frame (640x960 PNG, written on a utility queue). False when no display yet.
// Multitouch from the 3D phone's display (Option-drag: a mirrored second finger, as the 2D view): the fingers that
// changed in one mouse event, as one HID frame. Same layout as apprt/mac/Bridge.h and display_ios.mm.
extern "C" {
typedef struct { uint64_t id; int32_t phase, x, y; } PurplishTouch;   // phase 0 began, 1 moved, 2 ended
}
extern "C" void purplish_touches(const PurplishTouch* t, int n) {
    if (!host::g_display || n <= 0) return;
    std::vector<host::TouchPoint> pts;
    for (int i = 0; i < n; i++) pts.push_back({t[i].id, (host::TouchPhase)t[i].phase, t[i].x, t[i].y});
    if (host::g_display->cb.touches) host::g_display->cb.touches(pts);
    else if (host::g_display->cb.touch) host::g_display->cb.touch(pts[0].phase, pts[0].x, pts[0].y);
}
extern "C" bool purplish_save_png(const char* path) {
    return host::g_display && host::g_display->savePNG(path);
}
// Latest frame as a CGImage (+1, caller releases), or NULL before a display exists. The 3D phone (ui/Sources/Phone3D.swift)
// maps it onto the model's display.
extern "C" CGImageRef purplish_copy_frame_image(void) {
    return host::g_display ? host::g_display->makeImage() : nullptr;
}
// 3D phone, per rendered frame: copies the latest frame into `tex` (id<MTLTexture>, BGRA8, frame-sized) if it is
// newer than *serial; true if copied. No CGImage, no per-frame texture upload by SceneKit.
extern "C" bool purplish_frame_to_texture(void* tex, uint64_t* serial) {
    return host::g_display && tex && serial && host::g_display->copyToTexture((__bridge id<MTLTexture>)tex, serial);
}
extern "C" bool purplish_frame_size(int* w, int* h) {
    if (!host::g_display) return false;
    *w = host::g_display->w; *h = host::g_display->h;
    return true;
}
// false while the 3D phone covers the 2D screen view: skip drawing it. true draws the latest frame at once.
extern "C" void purplish_set_screen_shown(bool on) {
    g_screenShown.store(on, std::memory_order_relaxed);
    if (on && host::g_display) host::g_display->schedule();
}
