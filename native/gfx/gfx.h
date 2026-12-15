// Display user clients for ios-user: AppleCLCD (IOMobileFramebuffer) and IOCoreSurfaceRoot (IOSurface).
// Contracts: gfx/CONTRACTS.md. Hook-up: gfx/README.md.
#pragma once
#include <atomic>
#include <thread>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../kern/iokit/user_client.h"
#ifdef IOS_USER_SOFT_MMU
#include "mem/guest_mem.h"   // ios-web: surfaces are MemObject frames (UserClientHost::map_object)
#endif

namespace gfx {

// iPhone OS 1.x/2.x backlight: SpringBoard sets DisplayBrightnessFactor 0 on its HID services when it turns the
// screen off (the lock screen then ignores touches until Home wakes it). Composes black while set.
extern std::atomic<bool> display_dark;

using kern::iokit::UserClient;
using kern::iokit::UserClientHost;

constexpr int kIOReturnSuccess = 0;
constexpr int kIOReturnError = (int)0xe00002bc;
constexpr int kIOReturnNoMemory = (int)0xe00002bd;
constexpr int kIOReturnBadArgument = (int)0xe00002c2;
constexpr int kIOReturnUnsupported = (int)0xe00002c7;
constexpr int kIOReturnNoSpace = (int)0xe00002cd;
constexpr int kIOReturnNotFound = (int)0xe00002f0;

constexpr uint32_t kScreenW = 640, kScreenH = 960;   // defaults (iPhone 4); the run uses Config width/height
constexpr uint32_t kFmtBGRA = 0x42475241;  // 'BGRA': bytes B,G,R,A in memory
constexpr uint32_t kInfoSize = 0x4bc;       // IOSurface client info block
constexpr uint32_t kInfoSizeV3 = 0x4b8;     // iOS 3 info block (no tile-mode byte)
constexpr uint32_t kInfoSize13 = 0xdd0;     // iOS 13 64-bit IOSurfaceClient reply block (3536 bytes)

// One IOSurface. Its pixels live in guest memory of the task that created/wrapped it (`owner`).
struct Surface {
    uint32_t id = 0;
    uint32_t width = 0, height = 0, bytesPerRow = 0, offset = 0, pixelFormat = 0, allocSize = 0;
    uint16_t bytesPerElement = 0;
    uint8_t elemW = 1, elemH = 1;
    bool global = false, wrapped = false, tiled = false;
    // Shared backing (main build: UserClientHost::map_shared exists, surface not wrapped): pixels
    // plus one 16K page for the state block live in host memory, mapped into every task that
    // creates or looks the surface up. `maps` = guest address of that mapping per connection.
    std::shared_ptr<uint8_t> hostMem;  // munmap on last reference
#ifdef IOS_USER_SOFT_MMU
    // ios-web: the same block as contiguous MemObject frames (pixels + state page). The arena can
    // move when the frame pool grows, so the host pointer is asked for at every use.
    std::shared_ptr<mem::MemObject> memObj;
    bool hasHost() const { return (bool)memObj; }
    uint8_t* hostBase() const { return memObj->host_ptr(); }
#else
    bool hasHost() const { return (bool)hostMem; }
    uint8_t* hostBase() const { return hostMem.get(); }
#endif
    uint32_t hostSize = 0, stateOff = 0;
    std::map<UserClientHost*, uint32_t> maps;
    // Private backing (wrapped surfaces, standalone test): pixels in one task's guest memory.
    UserClientHost* owner = nullptr;  // whose address space holds the pixels
    uint32_t address = 0;             // guest address in owner (0 = not yet backed)
    uint32_t statePtr = 0;            // guest address of the shared state block in owner
    uint32_t seed = 1, useCount = 0, refs = 1;
    std::map<std::string, std::string> values;  // IOSurfaceSetValue: key -> serialized XML value
    // IOSurfacePlaneInfo (planar formats such as '420v'): offsets are from the surface base.
    struct Plane { uint32_t width = 0, height = 0, bytesPerRow = 0, offset = 0, size = 0; uint16_t bytesPerElement = 1; uint8_t elemW = 1, elemH = 1; };
    std::vector<Plane> planes;
    // iPhone OS 1-3 CoreSurface v1 'y420' (a movie frame): QuartzCore's software renderer reads surface contents as
    // BGRA (Kernel::patch_quartzcore2), so these surfaces also get a BGRA copy at kYuvShadowOff, which y420_shadow()
    // fills from the planes when the renderer draws the surface.
    bool yuvShadow = false;
};
constexpr uint32_t kYuvShadowOff = 0x100000;
// Convert surface `id`'s y420 planes into its BGRA shadow (no-op for any other surface). Called by the kernel.
void y420_shadow(uint32_t id);

// [pace] (perf on only): newest game frame serial held by `s`: a tag from an accel transfer into it, else a
// game present into one of its guest mappings (same size). 0 = none. Defined in surface.cpp.
uint32_t paceSerial(const Surface& s);

// Latest composed frame: width x height, 32-bit 0xAARRGGBB words (memory order B,G,R,A).
using PresentFn = std::function<void(const uint32_t* pixels, uint32_t width, uint32_t height)>;
// Guest clock for vsync timestamps: returns {now in guest mach ticks, ticks per second}.
using ClockFn = std::function<std::pair<uint64_t, uint64_t>()>;

struct Config {
    PresentFn present;      // called on the thread that issued SwapEnd
    ClockFn clock;          // default: host mach_absolute_time with the host timebase
    double vsyncHz = 60.0;
    uint32_t width = kScreenW, height = kScreenH;   // framebuffer size (device profile)
    bool trace = false;     // log every selector to stderr
    bool v6 = false;        // iOS 6 layouts: IOSurface client info block, 216-byte swap block
    bool info_v5 = false;
    bool swap_v6 = false;   // the 216-byte swap block alone (v6 implies it; iOS 4.3)   // with v6: iOS 5 info block (the iOS 6 one without the u64 state pointer at +8; 1344 bytes)
    bool v1 = false;        // iPhone OS 1.x CoreSurface protocol (IOCSBuffer* keys, 424-byte lock info; coresurface.cpp)
    // Swap: write the guest address's GL-rendered pixels into memory first (GL lazy flush, iOS 7). Null = off.
    std::function<void(uint32_t address)> sync_surface;
};

// State shared by every display client in the process (all tasks): the surface table, the screen.
// Guest panel rate now (Hz). Starts at Config::vsyncHz (experimental 120 Hz, main.cpp). The vsync loops and the
// iPhone display link follow it. One per process.
void set_vsync_hz(double hz);
double vsync_hz();
// Per-process cap (experimental 120 Hz): pid of the client that armed vsync -> its rate cap in
// Hz, 0 = none. A capped client gets every 2nd host tick at 120 (same phase for all), so App Store games that
// step once per frame keep their speed while backboardd and the rest stay at 120. nullptr = no caps.
void set_vsync_cap(std::function<double(int pid)> fn);
// A paced (capped) game just presented a GL frame (main.cpp gles_pace): frame generation follows it.
void note_paced_present();

class Gfx {
public:
    explicit Gfx(Config cfg);
    ~Gfx();
    Config cfg;

    // Surfaces.
    std::mutex mu;
    std::map<uint32_t, std::shared_ptr<Surface>> surfaces;
    uint32_t nextId = 2;  // 1 is the framebuffer's default layer surface
    std::shared_ptr<Surface> find(uint32_t id);
    // Make sure `s` has backing memory and a state block reachable from `host`. Returns false if
    // the surface lives in another task (cross-task sharing needs a host-mapping helper, see README).
    bool ensureMapped(Surface& s, UserClientHost* host);
    // Fill the 0x4bc client info block for `s` as seen from `host` (addresses in its task).
    void fillInfo(const Surface& s, UserClientHost* host, uint8_t* out);
    void fillInfo13(const Surface& s, UserClientHost* host, uint8_t* out);
    void writeState(Surface& s);  // push seed/use count into the guest state block

    // Apply the swap block (CONTRACTS.md "Swap block") to the persistent layer state, compose, present.
    void composeAndPresent(const uint8_t* swap140, size_t n = 0);   // n = block size (312: iOS 7 layout)
    // A connection's UserClientHost is going away: forget surfaces/state blocks that live in it.
    void dropHost(UserClientHost* host);
    std::mutex screenMu;           // guards screen and serialises present()
    std::vector<uint32_t> screen;  // last composed frame
    std::vector<uint32_t> composeSpare_;  // (screenMu) the frame before it: composeLayers reuses its memory
    std::atomic<uint64_t> frames{0};

    std::pair<uint64_t, uint64_t> now();

    // P1 (PURPLISH_PACE): accel transfer into surface `dst` starts / ends (backboardd's scaler copy). Lets a
    // deferred scanout wait for the copy into a layer surface instead of showing its old pixels. No-ops when
    // the switch is off.
    void transferBegin(uint32_t dst);
    void transferEnd(uint32_t dst);

private:
    // rot: 0, or the 216-byte swap block's per-layer turn (3 = 90 degrees clockwise, 1 = counter-clockwise).
    struct Layer { uint32_t id = 0; int32_t src[4] = {}, dst[4] = {}; uint32_t rot = 0; };
    Layer layers[3];                 // scanout state, persists across swaps (guarded by screenMu)
    uint32_t bgColor = 0xff000000u;
    void composeLayers(const Layer* cur, uint32_t bg, bool timed);   // pixels of cur[0..2] -> screen -> present
    struct Scanout;                  // P1 deferred scanout thread (surface.cpp); null = compose inside SwapEnd
    std::unique_ptr<Scanout> scan_;
    // iPhone OS 1.x: LayerKit draws straight into the framebuffer surface (id 1), never swaps; the LCD scans it.
    std::thread v1scan_;
    std::atomic<bool> v1stop_{false};
    std::map<UserClientHost*, std::pair<uint32_t, uint32_t>> statePages;  // host -> {page, next slot}
    uint32_t allocState(UserClientHost* host);
};

std::unique_ptr<UserClient> makeClcdClient(std::shared_ptr<Gfx> g);
std::unique_ptr<UserClient> makeCoreSurfaceClient(std::shared_ptr<Gfx> g, uint32_t type = 0);

// Register both factories with the iokit server (gfx/register.cpp; not built into the standalone test).
void registerUserClients(std::shared_ptr<Gfx> g);

}  // namespace gfx
