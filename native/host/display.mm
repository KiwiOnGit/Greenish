// AppKit + CoreAnimation implementation of host::Display. Plain Objective-C++ (ARC off-safe: manual retains
// are avoided by keeping ObjC objects in strong ivars of ObjC classes; build with -fobjc-arc).
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "display.h"

namespace host { class DisplayImpl; }

@interface IUScreenView : NSView
@property(nonatomic, assign) host::DisplayImpl* owner;
@property(nonatomic, strong) CALayer* gestureBar;
@end

@interface IUWindowDelegate : NSObject <NSWindowDelegate>
@property(nonatomic, assign) host::DisplayImpl* owner;
@end

namespace host {

class DisplayImpl final : public Display {
public:
    int w, h;
    DisplayCallbacks cb;
    bool headless;
    std::mutex mu;
    std::vector<uint32_t> frame;  // latest frame, tightly packed
    std::atomic<uint64_t> frames{0}, shown{0};
    std::atomic<bool> updatePending{false};
    NSWindow* window = nil;
    IUScreenView* view = nil;
    IUWindowDelegate* delegate = nil;
    bool mouseDown = false;
    bool gestureActive = false;
    bool gestureHoldFired = false;
    int gestureStartX = 0, gestureStartY = 0;
    uint64_t gestureSeq = 0;
    int fingers = 1;          // 2 while an Option-drag is down
    bool pan = false;         // Option+Shift: second finger keeps its offset (pan) instead of mirroring
    int panDx = 0, panDy = 0;

    void triggerHome() {
        if (!cb.button) return;
        cb.button(Button::HomePress, true);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(65 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (cb.button) cb.button(Button::HomePress, false);
        });
    }
    void triggerAppSwitcher() {
        if (!cb.button) return;
        cb.button(Button::HomePress, true);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(55 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (cb.button) cb.button(Button::HomePress, false);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(85 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
                if (cb.button) cb.button(Button::HomePress, true);
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(55 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
                    if (cb.button) cb.button(Button::HomePress, false);
                });
            });
        });
    }
    void layoutGestureBar(double dx = 0, double dy = 0, double scaleX = 1.0) {
        if (!view || !view.gestureBar) return;
        NSRect b = view.bounds;
        double s = std::min(b.size.width / w, b.size.height / h);
        double sw = w * s, sh = h * s;
        double ox = (b.size.width - sw) / 2, oy = (b.size.height - sh) / 2;
        double pillW = std::clamp(sw * 0.34, 80.0, 160.0) * scaleX;
        double pillH = std::max(4.0, std::round(sh * 0.006));
        double marginB = std::max(6.0, std::round(sh * 0.01));
        double px = ox + (sw - pillW) / 2.0 + std::clamp(dx * 0.25, -24.0, 24.0);
        double py = oy + marginB + std::clamp(-dy * 0.25, -4.0, 22.0);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        view.gestureBar.frame = CGRectMake(px, py, pillW, pillH);
        view.gestureBar.cornerRadius = pillH / 2.0;
        [CATransaction commit];
    }

    DisplayImpl(int ww, int hh, DisplayCallbacks c, bool hl) : w(ww), h(hh), cb(std::move(c)), headless(hl),
        frame((size_t)ww * hh, 0xff000000u) {}

    CGImageRef makeImage() {
        std::lock_guard<std::mutex> lk(mu);
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CFDataRef data = CFDataCreate(nullptr, (const UInt8*)frame.data(), (CFIndex)frame.size() * 4);
        CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
        // 32-bit little-endian 0xAARRGGBB words = BGRA bytes; the guest's alpha is ignored for the screen.
        CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, cs,
                                       kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst, dp, nullptr,
                                       false, kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        CFRelease(data);
        CGColorSpaceRelease(cs);
        return img;
    }

    void present(const uint32_t* px, int stride) override {
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int y = 0; y < h; y++) memcpy(&frame[(size_t)y * w], px + (size_t)y * stride, (size_t)w * 4);
        }
        frames++;
        if (headless || updatePending.exchange(true)) return;  // coalesce: one pending update at a time
        dispatch_async(dispatch_get_main_queue(), ^{
            updatePending = false;
            if (!view) return;
            CGImageRef img = makeImage();
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            view.layer.contents = (__bridge id)img;
            [CATransaction commit];
            CGImageRelease(img);
            shown++;
        });
    }

    bool savePNG(const std::string& path) override {
        CGImageRef img = makeImage();
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)path.c_str(),
                                                               (CFIndex)path.size(), false);
        CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1,
                                                                  nullptr);
        bool ok = false;
        if (d) {
            CGImageDestinationAddImage(d, img, nullptr);
            ok = CGImageDestinationFinalize(d);
            CFRelease(d);
        }
        CFRelease(url);
        CGImageRelease(img);
        return ok;
    }

    void createWindow(const std::string& title) {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSMenu* bar = [[NSMenu alloc] init];
        NSMenuItem* appItem = [[NSMenuItem alloc] init];
        [bar addItem:appItem];
        NSMenu* appMenu = [[NSMenu alloc] init];
        [appMenu addItemWithTitle:@"Quit" action:@selector(terminate:) keyEquivalent:@"q"];
        appItem.submenu = appMenu;
        NSApp.mainMenu = bar;

        // Fit 640x960 points on screen, at most 1:1.
        NSRect vis = NSScreen.mainScreen ? NSScreen.mainScreen.visibleFrame : NSMakeRect(0, 0, 1280, 800);
        double scale = std::min(1.0, std::min((vis.size.height - 60) / h, (vis.size.width - 40) / w));
        NSRect r = NSMakeRect(0, 0, std::floor(w * scale), std::floor(h * scale));
        window = [[NSWindow alloc] initWithContentRect:r
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                       NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
        window.title = [NSString stringWithUTF8String:title.c_str()];
        window.contentAspectRatio = NSMakeSize(w, h);
        window.releasedWhenClosed = NO;
        delegate = [[IUWindowDelegate alloc] init];
        delegate.owner = this;
        window.delegate = delegate;
        view = [[IUScreenView alloc] initWithFrame:r];
        view.owner = this;
        view.wantsLayer = YES;
        view.layer.backgroundColor = NSColor.blackColor.CGColor;
        view.layer.contentsGravity = kCAGravityResizeAspect;
        view.layer.magnificationFilter = kCAFilterLinear;
        view.layer.minificationFilter = kCAFilterTrilinear;
        CALayer* barLayer = [CALayer layer];
        barLayer.backgroundColor = [NSColor colorWithWhite:1.0 alpha:0.86].CGColor;
        barLayer.borderColor = [NSColor colorWithWhite:0.0 alpha:0.22].CGColor;
        barLayer.borderWidth = 0.5;
        barLayer.shadowColor = NSColor.blackColor.CGColor;
        barLayer.shadowOpacity = 0.45f;
        barLayer.shadowRadius = 2.5;
        barLayer.shadowOffset = CGSizeMake(0, -0.5);
        barLayer.zPosition = 100;
        [view.layer addSublayer:barLayer];
        view.gestureBar = barLayer;
        layoutGestureBar();
        window.contentView = view;
        [window makeFirstResponder:view];
        [window center];
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
    }

    // View point -> screen pixel, through the aspect-fit letterbox. False if outside the picture.
    bool toPixel(NSPoint p, int& x, int& y) {
        NSRect b = view.bounds;
        double s = std::min(b.size.width / w, b.size.height / h);
        double ox = (b.size.width - w * s) / 2, oy = (b.size.height - h * s) / 2;
        double fx = (p.x - ox) / s, fy = h - (p.y - oy) / s;  // AppKit y is up
        bool inside = fx >= 0 && fy >= 0 && fx < w && fy < h;
        x = (int)std::clamp(fx, 0.0, (double)w - 1);
        y = (int)std::clamp(fy, 0.0, (double)h - 1);
        return inside;
    }

    void mouse(NSEvent* e, TouchPhase ph) {
        int x, y;
        bool inside = toPixel([view convertPoint:e.locationInWindow fromView:nil], x, y);
        if (ph == TouchPhase::Began) {
            if (!inside) return;
            mouseDown = true;
            // Bottom 4.5% of screen: iOS 11 / iPhone X home indicator gesture bar zone.
            if (y >= (int)(h * 0.955)) {
                gestureActive = true;
                gestureHoldFired = false;
                gestureStartX = x;
                gestureStartY = y;
                gestureSeq++;
                layoutGestureBar(0, 0, 1.05);
                return;
            }
            gestureActive = false;
        } else if (!mouseDown) {
            return;
        }
        if (gestureActive) {
            int dxPx = x - gestureStartX;
            int dyPx = y - gestureStartY;  // negative = dragged upward
            NSRect b = view.bounds;
            double s = std::min(b.size.width / w, b.size.height / h);
            double dxPt = dxPx * s, dyPt = dyPx * s;
            if (ph == TouchPhase::Moved) {
                layoutGestureBar(dxPt, dyPt, gestureHoldFired ? 1.12 : 1.05);
                if (!gestureHoldFired && dyPx < -(int)(h * 0.05) && std::abs(dxPx) < (int)(w * 0.14)) {
                    uint64_t seq = ++gestureSeq;
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(240 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
                        if (gestureActive && !gestureHoldFired && gestureSeq == seq) {
                            gestureHoldFired = true;
                            layoutGestureBar(dxPt, dyPt, 1.12);
                            triggerAppSwitcher();
                        }
                    });
                } else {
                    gestureSeq++;
                }
            } else if (ph == TouchPhase::Ended) {
                mouseDown = false;
                gestureActive = false;
                gestureSeq++;
                layoutGestureBar(0, 0, 1.0);
                if (!gestureHoldFired) {
                    if (dyPx < -(int)(h * 0.04)) {
                        triggerHome();
                    } else if (std::abs(dxPx) > (int)(w * 0.14) && std::abs(dyPx) < (int)(h * 0.05)) {
                        triggerAppSwitcher();
                    }
                }
            }
            return;
        }
        if (ph == TouchPhase::Began) {
            NSEventModifierFlags m = e.modifierFlags;
            fingers = (m & NSEventModifierFlagOption) ? 2 : 1;
            pan = fingers == 2 && (m & NSEventModifierFlagShift);
            panDx = std::clamp(w / 4, 1, w - 1);  // pan: second finger a quarter screen to the side
            if (x + panDx >= w) panDx = -panDx;
            panDy = 0;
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

    void key(NSEvent* e, bool down) {
        if (e.ARepeat) return;
        NSString* c = e.charactersIgnoringModifiers.lowercaseString;
        if (!c.length) return;
        Button b;
        switch ([c characterAtIndex:0]) {
            case 'h': b = Button::Home; break;
            case 'p': b = Button::Power; break;
            case '=': case '+': b = Button::VolumeUp; break;
            case '-': b = Button::VolumeDown; break;
            default: return;
        }
        if (cb.button) cb.button(b, down);
    }

    void run() override {
        if (headless) return;
        [NSApp run];
    }

    void quit() override {
        if (headless) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            [NSApp stop:nil];
            // Post a dummy event so -run returns right away.
            NSEvent* ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
                                        modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0
                                                data2:0];
            [NSApp postEvent:ev atStart:YES];
        });
    }

    bool latestFrame(std::vector<uint32_t>& out) override {
        std::lock_guard<std::mutex> lk(mu);
        out = frame;
        return true;
    }

    uint64_t framesPresented() const override { return frames; }
    uint64_t framesShown() const override { return shown; }
};

std::unique_ptr<Display> Display::create(int width, int height, const std::string& title, DisplayCallbacks cb,
                                         bool headless) {
    auto d = std::make_unique<DisplayImpl>(width, height, std::move(cb), headless);
    if (!headless) {
        if (![NSThread isMainThread]) return nullptr;  // AppKit must be created on the main thread
        d->createWindow(title);
    }
    return d;
}

}  // namespace host

@implementation IUScreenView
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }
- (void)layout { [super layout]; if (self.owner) self.owner->layoutGestureBar(); }
- (void)mouseDown:(NSEvent*)e { self.owner->mouse(e, host::TouchPhase::Began); }
- (void)mouseDragged:(NSEvent*)e { self.owner->mouse(e, host::TouchPhase::Moved); }
- (void)mouseUp:(NSEvent*)e { self.owner->mouse(e, host::TouchPhase::Ended); }
- (void)keyDown:(NSEvent*)e { self.owner->key(e, true); }
- (void)keyUp:(NSEvent*)e { self.owner->key(e, false); }
@end

@implementation IUWindowDelegate
- (void)windowWillClose:(NSNotification*)n {
    if (self.owner->cb.closed) self.owner->cb.closed();
    [NSApp stop:nil];
}
@end
