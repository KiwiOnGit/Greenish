// UIKit + CoreAnimation implementation of host::Display for the iOS app build.
// The app (ios/) creates the screen view with purplish_make_screen_view() on the main thread and puts it in
// its window; Display::create() then binds to that view. Headless mode never touches UIKit.
#import <CoreMotion/CoreMotion.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

#include "display.h"
#include "hid/gps.h"
#include "perf.h"
#import "upscale.h"

namespace host { class DisplayImpl; }

@interface IUScreenView : UIView
@property(nonatomic, assign) host::DisplayImpl* owner;
@end

// One 60 Hz display link on the main thread (non-headless): drives the guest vsync (gfx/clcd.cpp; on unless
// PURPLISH_HOSTVSYNC=0) and counts ticks for perf. Frames are still shown as soon as they are presented (a
// show-on-tick variant was measured: it dropped ~25 frames per run and added ~6 ms latency for no gain).
@interface IUTicker : NSObject
- (void)tick:(CADisplayLink*)l;
@end
extern "C" void purplish_host_vsync(uint64_t ts_ns);   // gfx/clcd.cpp
extern "C" double purplish_vsync_hz();                  // gfx/clcd.cpp: guest panel rate now
static bool g_hostVsync = false;

static IUScreenView* g_view = nil;
static PUUpscaler* g_up = nil;   // Metal upscaler over the view (nil: layer.contents path)
extern "C" __attribute__((weak)) void purplish_on_first_frame(void);   // app hook (apprt/ios), optional

extern "C" UIView* purplish_make_screen_view(void) {
    if (!g_view) {
        g_view = [[IUScreenView alloc] initWithFrame:CGRectMake(0, 0, 320, 480)];
        g_view.backgroundColor = UIColor.blackColor;
        g_view.layer.contentsGravity = kCAGravityResizeAspect;
        g_view.multipleTouchEnabled = YES;   // every finger goes to the guest (hid::kMaxFingers)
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
    std::atomic<bool> screenBlack{false};  // true when guest screen is asleep/idle (enables Tap-to-Wake)
    std::atomic<bool> updatePending{false};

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

    std::atomic<uint64_t> enqueuedAt{0};   // perf: when the pending main-queue update was enqueued
    uint32_t frameSerial = 0;              // [pace]: game frame serial of `frame` (under mu)
    void present(const uint32_t* px, int stride) override {
        uint64_t t0 = perf::on ? perf::now_ns() : 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int y = 0; y < h; y++) memcpy(&frame[(size_t)y * w], px + (size_t)y * stride, (size_t)w * 4);
            // Until the first non-black frame: scan it (ignores alpha and near-black noise). Stops after.
            if (!lit.load(std::memory_order_relaxed))
                for (uint32_t p : frame)
                    if (p & 0x00f0f0f0u) { lit.store(true, std::memory_order_relaxed); break; }
            // Fast sparse check (64 pixels) to detect when iOS 8 goes idle/black so Tap-to-Wake can wake it.
            if (lit.load(std::memory_order_relaxed)) {
                bool anyLit = false;
                size_t step = std::max<size_t>(1, frame.size() / 64);
                for (size_t i = 0; i < frame.size(); i += step) {
                    if (frame[i] & 0x00f0f0f0u) { anyLit = true; break; }
                }
                screenBlack.store(!anyLit, std::memory_order_relaxed);
            }
            if (perf::on) frameSerial = perf::pace_current();   // [pace]: game frame in this copy
        }
        if (perf::on) perf::present_copied_slow(perf::now_ns() - t0);
        if (frames++ == 0 && purplish_on_first_frame) purplish_on_first_frame();
        schedule();
    }

    // Draws `frame` on the 2D view on the main thread (one pending update at a time).
    void schedule() {
        if (headless || !g_screenShown.load(std::memory_order_relaxed) || updatePending.exchange(true)) return;
        if (perf::on) enqueuedAt.store(perf::now_ns(), std::memory_order_relaxed);
        dispatch_async(dispatch_get_main_queue(), ^{
            uint64_t tq = enqueuedAt.load(std::memory_order_relaxed);   // before a new present can re-enqueue
            updatePending = false;
            if (!g_view) return;
            uint32_t ser = 0;
            if (perf::on) { std::lock_guard<std::mutex> lk(mu); ser = frameSerial; }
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
            perf::shown(tq);
            if (perf::on) perf::pace_shown_slow(ser);
        });
    }

    // The caller (main.cpp's glue thread) also injects script/touch input: only the frame copy happens here;
    // PNG encoding (tens of ms) runs on a serial utility queue. Returns true once queued.
    bool savePNG(const std::string& path) override {
        CGImageRef img = makeImage();
        static dispatch_queue_t q = dispatch_queue_create("com.olliemunday.purplish.png",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        std::string p = path;
        dispatch_async(q, ^{ encodePNG(img, p); });   // encodePNG releases img
        return true;
    }
    static bool encodePNG(CGImageRef img, const std::string& path) {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8*)path.c_str(), (CFIndex)path.size(), false);
        CGImageDestinationRef d = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr);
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

    // View points -> screen pixels through the aspect-fit letterbox. Each UITouch object lives for the whole
    // touch, so its pointer is the finger's stable id.
    void touches(NSSet<UITouch*>* set, TouchPhase ph) {
        // Tap-to-Wake: if iOS 8 went idle/black, a tap wakes it by sending a Home button press.
        if (ph == TouchPhase::Began && screenBlack.load(std::memory_order_relaxed) && cb.button) {
            cb.button(Button::HomePress, true);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(65 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
                if (cb.button) cb.button(Button::HomePress, false);
            });
            return;
        }
        CGRect b = g_view.bounds;
        double s = std::min(b.size.width / w, b.size.height / h);
        double ox = (b.size.width - w * s) / 2, oy = (b.size.height - h * s) / 2;
        std::vector<TouchPoint> pts;
        for (UITouch* t in set) {
            CGPoint p = [t locationInView:g_view];
            double fx = (p.x - ox) / s, fy = (p.y - oy) / s;
            pts.push_back({(uint64_t)(uintptr_t)(__bridge void*)t, ph, (int)std::clamp(fx, 0.0, (double)w - 1),
                           (int)std::clamp(fy, 0.0, (double)h - 1)});
        }
        if (pts.empty()) return;
        if (cb.touches) cb.touches(pts);
        else if (cb.touch) cb.touch(ph, pts[0].x, pts[0].y);
    }

    // UIApplication drives the main thread; ios_user_main runs on a background thread, where run()
    // stands in for the desktop event loop: it blocks until quit() (main.cpp ends the run when it returns).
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
    void motionWanted(int sensor, uint32_t us) override;
};

static DisplayImpl* g_display = nullptr;

// Starts/stops one CoreMotion sensor (main queue); set up with the motion feed in Display::create. Nil when
// motion is off (PURPLISH_MOTION=0).
static void (^g_motionApply)(int sensor, uint32_t us) = nil;
void DisplayImpl::motionWanted(int sensor, uint32_t us) {
    // Polled every 0.5 s by main.cpp: act only on a change. Kept across displays (device switch), as the sensors are.
    static std::atomic<uint32_t> last[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    if (sensor < 0 || sensor > 2 || last[sensor].exchange(us) == us) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (g_motionApply) g_motionApply(sensor, us);
    });
}

std::unique_ptr<Display> Display::create(int width, int height, const std::string&, DisplayCallbacks cb, bool headless) {
    auto d = std::make_unique<DisplayImpl>(width, height, std::move(cb), headless);
    if (!headless) g_display = d.get();
    if (!headless) gps::set_host_start(start_location);   // host CoreLocation for the guest's GPS (host/location.mm)
    const char* hv = getenv("PURPLISH_HOSTVSYNC");
    g_hostVsync = !hv || atoi(hv) != 0;
    // A host app that switches devices creates a new display in the same process (main.cpp runs again): the
    // display link, motion and battery are set up once and always feed the current display (g_display).
    static bool hooked = false;
    const bool first = !headless && !hooked;
    if (first) hooked = true;
    // 60 Hz locked: iOS 6 backboardd/CoreAnimation assume a 60 Hz panel (period in the vsync message).
    // Experimental 120 Hz (cb.vsyncHz from PURPLISH_VSYNC_HZ, main.cpp; iOS 6 only): the guest panel and this
    // link move together. Set at each display (each iOS start), so the setting applies without relaunching the app.
    // The link runs on its own user-interactive thread, not the main run loop: main-thread work (SwiftUI, the 3D
    // view's SceneKit, touch handling) delayed or skipped ticks, and with them the guest's vsync. iPhone 16 Pro, Real
    // Size with SceneKit at 120 Hz: 56 ticks/s, guest vsync jitter 43 ms. PURPLISH_VSYNC_MAIN=1: old main-thread link.
    if (!headless && (perf::on || g_hostVsync)) {
        const float hz = (float)d->cb.vsyncHz;
        static CFRunLoopRef linkLoop = nullptr;
        static std::once_flag once;
        std::call_once(once, [] {
            const char* vm = getenv("PURPLISH_VSYNC_MAIN");
            if (vm && atoi(vm) != 0) { linkLoop = CFRunLoopGetMain(); return; }
            __block dispatch_semaphore_t ready = dispatch_semaphore_create(0);
            NSThread* t = [[NSThread alloc] initWithBlock:^{
                pthread_setname_np("purplish.vsync-link");
                linkLoop = CFRunLoopGetCurrent();
                // A source keeps the loop alive until the link is added.
                CFRunLoopSourceContext ctx = {};
                CFRunLoopSourceRef keep = CFRunLoopSourceCreate(nullptr, 0, &ctx);
                CFRunLoopAddSource(linkLoop, keep, kCFRunLoopCommonModes);
                dispatch_semaphore_signal(ready);
                CFRunLoopRun();
            }];
            t.qualityOfService = NSQualityOfServiceUserInteractive;
            [t start];
            dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
        });
        CFRunLoopRef loop = linkLoop;
        CFRunLoopPerformBlock(loop, kCFRunLoopCommonModes, ^{
            static IUTicker* ticker = [IUTicker new];
            static CADisplayLink* l = nil;
            if (!l) {
                l = [CADisplayLink displayLinkWithTarget:ticker selector:@selector(tick:)];
                [l addToRunLoop:[NSRunLoop currentRunLoop] forMode:NSRunLoopCommonModes];
            }
            l.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
        });
        CFRunLoopWakeUp(loop);
    }
    // Device motion -> guest accelerometer + gyro HID services (iOS 6 profile). Raw CoreMotion samples at
    // 100 Hz, turned from the host's device frame into its window's frame: the guest screen is always drawn
    // upright in the window, so the guest must feel the window's "up". The host UI is portrait-only (iPhone and
    // iPad), so this is normally no turn; it covers an iPadOS that turns the window anyway. The guest's locationd does its own fusion and calibration as it would with the
    // real sensors. PURPLISH_MOTION=0 turns it off.
    const char* mv = getenv("PURPLISH_MOTION");
    if (first && d->cb.motion && (!mv || atoi(mv) != 0)) {
        static std::atomic<int> uiOrient{(int)UIInterfaceOrientationPortrait};
        auto motion = [](MotionSample m) {
            // Device x right, y up (portrait). Landscape Right (Home on the right): device up is window left.
            auto turn = [](float& x, float& y) {
                float dx = x, dy = y;
                switch ((UIInterfaceOrientation)uiOrient.load(std::memory_order_relaxed)) {
                case UIInterfaceOrientationPortraitUpsideDown: x = -dx; y = -dy; break;
                case UIInterfaceOrientationLandscapeRight: x = -dy; y = dx; break;
                case UIInterfaceOrientationLandscapeLeft: x = dy; y = -dx; break;
                default: break;
                }
            };
            turn(m.ax, m.ay); turn(m.gx, m.gy); turn(m.mx, m.my);
            if (g_display && g_display->cb.motion) g_display->cb.motion(m);
        };
        dispatch_async(dispatch_get_main_queue(), ^{
            // The window's orientation, read on the main thread (UIKit) for the motion queue.
            static NSTimer* orientTimer = [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer*) {
                for (UIScene* sc in UIApplication.sharedApplication.connectedScenes)
                    if ([sc isKindOfClass:UIWindowScene.class] && sc.activationState != UISceneActivationStateUnattached) {
                        uiOrient.store((int)((UIWindowScene*)sc).effectiveGeometry.interfaceOrientation, std::memory_order_relaxed);
                        break;
                    }
            }];
            (void)orientTimer;
            static CMMotionManager* mm = [CMMotionManager new];
            static NSOperationQueue* q = [NSOperationQueue new];
            q.maxConcurrentOperationCount = 1;
            // Each sensor runs only while the guest wants it (its ReportInterval, main.cpp -> motionWanted), at that
            // rate: at the Home screen iOS 6 asks for no gyro or compass and for the accelerometer at 10 Hz half the
            // time, so the old always-on 100 + 100 + 50 Hz feed woke the app ~250 times a second for samples hid.cpp
            // then dropped. Floors: 100 Hz accelerometer and gyro, 50 Hz compass (the rates the feed used to run at).
            g_motionApply = ^(int sensor, uint32_t us) {
                if (sensor == 0 && mm.accelerometerAvailable) {
                    if (!us) { [mm stopAccelerometerUpdates]; return; }
                    mm.accelerometerUpdateInterval = std::max<uint32_t>(us, 10000) / 1e6;
                    if (!mm.accelerometerActive)
                        [mm startAccelerometerUpdatesToQueue:q withHandler:^(CMAccelerometerData* a, NSError*) {
                            if (!a) return;
                            MotionSample m;
                            m.hasAccel = true;
                            m.ax = (float)a.acceleration.x, m.ay = (float)a.acceleration.y, m.az = (float)a.acceleration.z;
                            motion(m);
                        }];
                } else if (sensor == 1 && mm.gyroAvailable) {
                    if (!us) { [mm stopGyroUpdates]; return; }
                    mm.gyroUpdateInterval = std::max<uint32_t>(us, 10000) / 1e6;
                    if (!mm.gyroActive)
                        [mm startGyroUpdatesToQueue:q withHandler:^(CMGyroData* g, NSError*) {
                            if (!g) return;
                            MotionSample m;
                            m.hasGyro = true;
                            m.gx = (float)g.rotationRate.x, m.gy = (float)g.rotationRate.y, m.gz = (float)g.rotationRate.z;
                            motion(m);
                        }];
                } else if (sensor == 2 && mm.magnetometerAvailable) {
                    // Magnetometer -> guest compass (locationd computes the heading). CoreMotion's calibrated field
                    // (device motion, host hard-iron bias removed) once it has one, else the raw magnetometer: the
                    // guest's own calibrator then has to learn the host's bias (figure-eight motion).
                    if (!us) { [mm stopDeviceMotionUpdates]; [mm stopMagnetometerUpdates]; return; }
                    double iv = std::max<uint32_t>(us, 20000) / 1e6;
                    mm.magnetometerUpdateInterval = iv;
                    mm.deviceMotionUpdateInterval = iv;
                    if (!mm.magnetometerActive) [mm startMagnetometerUpdates];
                    if (!mm.deviceMotionActive)
                        [mm startDeviceMotionUpdatesUsingReferenceFrame:CMAttitudeReferenceFrameXArbitraryCorrectedZVertical toQueue:q
                                                            withHandler:^(CMDeviceMotion* dm, NSError*) {
                            MotionSample m;
                            CMCalibratedMagneticField f = dm ? dm.magneticField : CMCalibratedMagneticField{};
                            if (dm && f.accuracy != CMMagneticFieldCalibrationAccuracyUncalibrated) {
                                m.mx = (float)f.field.x, m.my = (float)f.field.y, m.mz = (float)f.field.z;
                            } else if (CMMagnetometerData* r = mm.magnetometerData) {
                                m.mx = (float)r.magneticField.x, m.my = (float)r.magneticField.y, m.mz = (float)r.magneticField.z;
                            } else {
                                return;
                            }
                            m.hasMag = true;
                            motion(m);
                        }];
                }
                if (getenv("PURPLISH_MOTION_TRACE")) fprintf(stderr, "[host] motion: sensor %d interval %u us\n", sensor, us);
            };
            fprintf(stderr, "[host] motion: accelerometer %s, gyro %s, magnetometer %s (on demand: run while the guest asks)\n",
                    mm.accelerometerAvailable ? "present" : "absent", mm.gyroAvailable ? "present" : "absent",
                    mm.magnetometerAvailable ? "present" : "absent");
        });
    }
    // Device battery -> guest IOPMPowerSource (status bar level and charging bolt). The Simulator
    // reports level -1 / unknown: then nothing is sent and the guest keeps its full, plugged-in battery.
    if (first && d->cb.battery) {
        auto battery = [](int pct, bool charging, bool external) {
            if (g_display && g_display->cb.battery) g_display->cb.battery(pct, charging, external);
        };
        dispatch_async(dispatch_get_main_queue(), ^{
            UIDevice* dev = UIDevice.currentDevice;
            dev.batteryMonitoringEnabled = YES;
            static dispatch_queue_t bq = dispatch_queue_create("purplish.battery", DISPATCH_QUEUE_SERIAL);
            void (^update)(NSNotification*) = ^(NSNotification*) {
                float level = dev.batteryLevel;
                UIDeviceBatteryState st = dev.batteryState;
                if (level < 0 || st == UIDeviceBatteryStateUnknown) return;
                int pct = (int)lroundf(level * 100);
                bool external = st == UIDeviceBatteryStateCharging || st == UIDeviceBatteryStateFull;
                bool charging = st == UIDeviceBatteryStateCharging && pct < 100;
                dispatch_async(bq, ^{ battery(pct, charging, external); });   // takes the kernel IPC lock
            };
            NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
            [nc addObserverForName:UIDeviceBatteryLevelDidChangeNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:update];
            [nc addObserverForName:UIDeviceBatteryStateDidChangeNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:update];
            update(nil);
            fprintf(stderr, "[host] battery: level %.2f state %d\n", dev.batteryLevel, (int)dev.batteryState);
        });
    }
    return d;
}

}  // namespace host

@implementation IUTicker
- (void)tick:(CADisplayLink*)l {
    // Experimental 120 Hz: the guest rate drops to 60 while an installed app is in front (main.cpp); follow it.
    if (float hz = (float)purplish_vsync_hz(); hz >= 30 && hz != l.preferredFrameRateRange.preferred)
        l.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
    if (g_hostVsync) {   // vsync time on the steady clock: now minus how late this callback runs
        uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        double late = CACurrentMediaTime() - l.timestamp;
        purplish_host_vsync(late > 0 && late < 0.1 ? now - (uint64_t)(late * 1e9) : now);
    }
    perf::host_tick();
}
@end

@implementation IUScreenView
- (void)layoutSubviews {
    [super layoutSubviews];
    if (g_up) [g_up setSize:self.bounds.size scale:self.window ? self.window.screen.scale : UIScreen.mainScreen.scale];
}
- (void)touchesBegan:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e {
    if (host::g_display) host::g_display->touches(t, host::TouchPhase::Began);
}
- (void)touchesMoved:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e {
    if (host::g_display) host::g_display->touches(t, host::TouchPhase::Moved);
}
- (void)touchesEnded:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e {
    if (host::g_display) host::g_display->touches(t, host::TouchPhase::Ended);
}
- (void)touchesCancelled:(NSSet<UITouch*>*)t withEvent:(UIEvent*)e {
    if (host::g_display) host::g_display->touches(t, host::TouchPhase::Ended);
}
@end

// Hardware buttons from the app's on-screen phone: 0 Home, 1 Power, 2 Volume up, 3 Volume down,
// 4 ring/silent switch (down = true: ring, false: silent).
extern "C" void purplish_button(int b, bool down) {
    if (host::g_display && host::g_display->cb.button) host::g_display->cb.button((host::Button)b, down);
}
extern "C" uint64_t purplish_frames_presented(void) { return host::g_display ? host::g_display->framesPresented() : 0; }
// Show FPS: guest GL frames presented (gles/src/host.cpp; 0 without the GL host).
extern "C" uint64_t gles_present_frames;
extern "C" uint64_t purplish_gl_frames(void) { return __atomic_load_n(&gles_present_frames, __ATOMIC_RELAXED); }
extern "C" void purplish_frame_unlit(void) {   // warm reboot: the boot logo covers the screen again until a lit frame
    if (host::g_display) host::g_display->lit.store(false, std::memory_order_relaxed);
}
extern "C" bool purplish_frame_lit(void) {   // a non-black frame has been presented (Bridge.swift: boot logo off)
    return host::g_display && host::g_display->lit.load(std::memory_order_relaxed);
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
// One-finger touch in screen pixels: phase 0 began, 1 moved, 2 ended (the 3D phone's display).
extern "C" void purplish_touch(int phase, int x, int y) {
    if (!host::g_display) return;
    std::vector<host::TouchPoint> pts{{0, (host::TouchPhase)phase, x, y}};
    if (host::g_display->cb.touches) host::g_display->cb.touches(pts);
    else if (host::g_display->cb.touch) host::g_display->cb.touch((host::TouchPhase)phase, x, y);
}
// Multitouch from the 3D phone's display: every finger that changed in one UIKit event, as one HID frame
// (DisplayCallbacks::touches). id = a stable value per finger (the UITouch pointer). Same layout as apprt/ios/Bridge.h.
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
