// Host display window for ios-user: shows the latest presented frame (640x960 portrait, scaled to fit),
// turns the mouse into touches (Option-drag: two-finger pinch mirrored around the centre, Option+Shift-drag:
// two-finger pan) and keys into hardware buttons.
//
// Threading: AppKit lives on the main thread. create() and run() must be called on the main thread;
// present() and quit() may be called from any thread (guest threads). Headless mode never touches
// AppKit, so it works from any thread and without a window server.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace host {

enum class TouchPhase { Began, Moved, Ended };
struct TouchPoint {
    uint64_t id;   // stable for the life of one finger (UITouch pointer, mouse finger 0/1)
    TouchPhase phase;
    int x, y;      // screen pixels, clamped
};
// Ringer: switch level (down = ring, up = silent). Home is a touch on the button: on Touch ID devices the guest's
// sensor state decides whether it is a press (bio::home_touch); HomePress is a press with no finger on the sensor.
enum class Button { Home, Power, VolumeUp, VolumeDown, Ringer, HomePress };

// One CoreMotion sample in the device frame (portrait: +x right, +y up, +z out of the screen).
struct MotionSample {
    bool hasAccel = false, hasGyro = false, hasMag = false;
    float ax = 0, ay = 0, az = 0;   // g (gravity included, upright portrait reads about (0, -1, 0))
    float gx = 0, gy = 0, gz = 0;   // rad/s
    float mx = 0, my = 0, mz = 0;   // µT, magnetic field (calibrated by CoreMotion when it can be)
};

struct DisplayCallbacks {
    // Screen pixel coordinates (0..width-1, 0..height-1), clamped to the screen.
    std::function<void(TouchPhase, int x, int y)> touch;
    // Multitouch: every finger that changed in one host event. When set it is used instead of touch.
    std::function<void(const std::vector<TouchPoint>&)> touches;
    std::function<void(Button, bool down)> button;
    std::function<void(const MotionSample&)> motion;   // iPhone app: CoreMotion; Mac app: gravity for the rotate buttons (purplish_motion)
    double vsyncHz = 60;   // guest panel rate; the iPhone app's display link follows it (experimental 120 Hz)
    // Host apps (iPhone: UIDevice; Mac: IOPowerSources): percent 0..100, charging, on external power. Off the main thread.
    std::function<void(int percent, bool charging, bool external)> battery;
    std::function<void()> closed;  // window closed / app quitting
};

class Display {
public:
    // headless = true: no window; frames are only kept for savePNG().
    static std::unique_ptr<Display> create(int width, int height, const std::string& title, DisplayCallbacks cb,
                                           bool headless);
    virtual ~Display() = default;

    // Copy a frame (0xAARRGGBB words, B,G,R,A in memory, `stridePixels` per row). Any thread.
    virtual void present(const uint32_t* pixels, int stridePixels) = 0;
    // Write the latest frame as PNG. Any thread. Returns false on failure.
    virtual bool savePNG(const std::string& path) = 0;
    // Run the AppKit loop on the main thread until quit() (no-op in headless mode).
    virtual void run() = 0;
    virtual void quit() = 0;
    virtual uint64_t framesPresented() const = 0;
    virtual uint64_t framesShown() const = 0;  // frames that reached the window's layer (main thread)
    // Copy of the latest frame (width*height words, as present() takes them). Any thread. False when this
    // display keeps no copy (host apps); the embedding API (host/api.h) needs it.
    virtual bool latestFrame(std::vector<uint32_t>& out) { return false; }
    // The guest's sensor report interval (its HID services' ReportInterval; 0 = nobody listening). The iPhone app
    // runs each CoreMotion sensor only while the guest wants it, at that rate. sensor: 0 accel, 1 gyro, 2 compass.
    virtual void motionWanted(int sensor, uint32_t us) {}
};

// Host apps (iPhone, Mac): CoreLocation -> gps::set_fix (host/location.mm).
void start_location();

}  // namespace host
