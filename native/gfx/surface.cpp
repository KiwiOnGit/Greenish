// Gfx: the shared surface table and the screen compositor.
#ifdef IOS_USER_SOFT_MMU
#include "kern/host_time.h"   // ios-web: no <mach/...> headers
#else
#include <mach/mach_time.h>
#endif
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#ifdef __APPLE__
#include <pthread.h>
#endif

#include "gfx.h"
#include "host/perf.h"
#include "kern/qos.h"

namespace gfx {

static inline void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
// A guest address in an 8-byte (mach_vm_address_t) slot: va for a 64-bit client (offset + 4 GB, kern/abi64.h).
static inline void put_addr(uint8_t* p, uint32_t a, bool is64) { uint64_t v = is64 && a ? (1ull << 32) + a : a; memcpy(p, &v, 8); }
static inline uint32_t get32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
[[maybe_unused]] static constexpr bool kPaceDefault = true;   // P1 deferred scanout; PURPLISH_PACE=0 composes inside SwapEnd

static std::atomic<Gfx*> g_current{nullptr};   // for y420_shadow (one display per emulator)

Gfx::Gfx(Config c) : cfg(std::move(c)), screen(cfg.width * cfg.height, 0xff000000u) {
    g_current = this;
    set_vsync_hz(cfg.vsyncHz);
    // The framebuffer's default layer surface (GetLayerDefaultSurface returns id 1). Backing is
    // allocated lazily in the first task that looks it up.
    auto s = std::make_shared<Surface>();
    s->id = 1;
    s->width = cfg.width;
    s->height = cfg.height;
    s->bytesPerRow = cfg.width * 4;
    s->bytesPerElement = 4;
    s->pixelFormat = kFmtBGRA;
    s->allocSize = cfg.width * cfg.height * 4;  // 0x258000 at 640x960
    s->global = true;
    surfaces[1] = s;
#ifndef IOS_USER_COOPERATIVE
    const char* e = getenv("PURPLISH_PACE");
    if (!e) e = getenv("IOSUSER_PACE");
    if (e ? atoi(e) != 0 : kPaceDefault) scan_ = std::make_unique<Scanout>(this);
    if (cfg.v1)
        v1scan_ = std::thread([this] {
            pthread_setname_np("v1-scanout");
            // The display controller scans the swapped layers out every refresh, so pixels the render
            // server writes after SwapEnd still reach the screen. Before the first swap: the framebuffer (id 1).
            Layer fb[3] = {};
            fb[0].id = 1;
            fb[0].src[2] = fb[0].dst[2] = (int32_t)cfg.width;
            fb[0].src[3] = fb[0].dst[3] = (int32_t)cfg.height;
            while (!v1stop_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                Layer cur[3];
                uint32_t bg;
                {
                    std::lock_guard<std::mutex> lk(screenMu);
                    for (int L = 0; L < 3; L++) cur[L] = layers[L];
                    bg = bgColor;
                }
                if (!cur[0].id && !cur[1].id && !cur[2].id) { for (int L = 0; L < 3; L++) cur[L] = fb[L]; bg = 0xff000000u; }
                bool backed = false;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (int L = 0; L < 3; L++)
                        if (cur[L].id) { auto s = find(cur[L].id); if (s && s->hasHost()) backed = true; }
                }
                if (backed || display_dark.load(std::memory_order_relaxed)) composeLayers(cur, bg, false);
            }
        });
#endif
}

#ifndef IOS_USER_COOPERATIVE
// P1 deferred scanout (PURPLISH_PACE=1). Real IOMobileFramebuffer queues a swap and the display controller
// latches it at the next vblank, so a scaler transfer into the layer surface that lands just after SwapEnd
// is still on screen. Here SwapEnd used to compose synchronously: when backboardd's surface-copy thread
// (accel transfer into framebuffer surface X) lost the race to its swap thread (SwapEnd naming X), the
// screen showed X's old pixels, the game frame from 2 ticks before (measured ~13 back-steps per second in
// Fruit Ninja). Now SwapEnd applies the layer state and hands the pixels to this thread, which composes as
// soon as every layer surface that is a transfer target (a transfer ended into it in the last 250 ms) has
// had a transfer since it was last scanned out, and none is mid-copy; at most PURPLISH_PACE_WAIT_MS
// (default 4) after the SwapEnd.
struct Gfx::Scanout {
    using clk = std::chrono::steady_clock;
    struct XS { uint64_t done = 0, scanned = 0; clk::time_point last{}; bool busy = false; };
    Gfx* g;
    std::mutex m;
    std::condition_variable cv;
    bool pending = false, stop = false;
    Layer cur[3];
    uint32_t bg = 0;
    clk::time_point tSwap{};
    std::map<uint32_t, XS> xs;
    clk::duration wait;
    std::thread th;

    explicit Scanout(Gfx* gg) : g(gg) {
        const char* w = getenv("PURPLISH_PACE_WAIT_MS");
        if (!w) w = getenv("IOSUSER_PACE_WAIT_MS");
        wait = std::chrono::microseconds((int64_t)((w ? atof(w) : 4.0) * 1000));
        fprintf(stderr, "[pace] deferred scanout on (wait %.1f ms)\n", std::chrono::duration<double, std::milli>(wait).count());
        th = std::thread([this] { run(); });
    }
    ~Scanout() {
        { std::lock_guard<std::mutex> lk(m); stop = true; }
        cv.notify_all();
        if (th.joinable()) th.join();
    }
    std::mutex composeMu;   // one compose at a time (this thread or a synchronous SwapEnd compose)
    uint64_t gen = 0;       // bumped (under m) by a synchronous compose: an older snapshot is then dropped
    // A swap naming a surface without host backing (wrapped, pixels read through its task) composes inside
    // SwapEnd as before: reading it off the IPC lock could race the task going away. Drops a pending scanout.
    void sync(Gfx* gg, const Layer* c, uint32_t b) {
        { std::lock_guard<std::mutex> lk(m); pending = false; gen++; }
        std::lock_guard<std::mutex> cl(composeMu);
        gg->composeLayers(c, b, true);
    }
    void submit(const Layer* c, uint32_t b) {
        {
            std::lock_guard<std::mutex> lk(m);
            for (int L = 0; L < 3; L++) cur[L] = c[L];
            bg = b;
            if (!pending) tSwap = clk::now();   // a swap still waiting keeps its deadline; its layers are superseded
            pending = true;
        }
        cv.notify_all();
    }
    void transfer(uint32_t dst, bool begin) {
        {
            std::lock_guard<std::mutex> lk(m);
            XS& x = xs[dst];
            x.busy = begin;
            if (!begin) { x.done++; x.last = clk::now(); }
        }
        if (!begin) cv.notify_all();
    }
    bool ready(clk::time_point now) {
        for (int L = 0; L < 3; L++) {
            if (!cur[L].id) continue;
            auto it = xs.find(cur[L].id);
            if (it == xs.end()) continue;
            const XS& x = it->second;
            if (x.busy) return false;
            if (now - x.last < std::chrono::milliseconds(250) && x.done <= x.scanned) return false;
        }
        return true;
    }
    void run() {
#ifdef __APPLE__
        pthread_setname_np("scanout");
#endif
        kern::qos::host_thread_ui("scanout");
        std::unique_lock<std::mutex> lk(m);
        for (;;) {
            cv.wait(lk, [&] { return pending || stop; });
            if (stop) return;
            auto t0 = clk::now(), dl = tSwap + wait;
            bool waited = false, timedout = false;
            for (;;) {
                auto now = clk::now();
                if (ready(now)) break;
                if (now >= dl) { timedout = true; break; }
                waited = true;
                cv.wait_until(lk, dl);
                if (stop) return;
            }
            Layer c[3];
            for (int L = 0; L < 3; L++) {
                c[L] = cur[L];
                auto it = c[L].id ? xs.find(c[L].id) : xs.end();
                if (it != xs.end()) it->second.scanned = it->second.done;
            }
            uint32_t b = bg;
            uint64_t mygen = gen;
            pending = false;
            if (xs.size() > 64) xs.clear();   // surfaces come and go; a stale entry only costs one early wait
            lk.unlock();
            if (perf::on) perf::pace_scan(waited, timedout, (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now() - t0).count());
            {
                std::lock_guard<std::mutex> cl(composeMu);
                bool stale;
                { std::lock_guard<std::mutex> g2(m); stale = gen != mygen; }
                if (!stale) g->composeLayers(c, b, false);   // a synchronous compose of a newer swap won: skip
            }
            lk.lock();
        }
    }
};
void Gfx::transferBegin(uint32_t dst) { if (scan_) scan_->transfer(dst, true); }
void Gfx::transferEnd(uint32_t dst) { if (scan_) scan_->transfer(dst, false); }
#else
struct Gfx::Scanout {
    void submit(const Layer*, uint32_t) {}
    void sync(Gfx*, const Layer*, uint32_t) {}
};
void Gfx::transferBegin(uint32_t) {}
void Gfx::transferEnd(uint32_t) {}
#endif

Gfx::~Gfx() {
    Gfx* self = this;
    g_current.compare_exchange_strong(self, nullptr);
    v1stop_ = true;
    if (v1scan_.joinable()) v1scan_.join();
}

std::pair<uint64_t, uint64_t> Gfx::now() {
    if (cfg.clock) return cfg.clock();
#ifdef IOS_USER_SOFT_MMU
    static kern::HostTimebase tb = [] { kern::HostTimebase t; mach_timebase_info(&t); return t; }();
#else
    static mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t t; mach_timebase_info(&t); return t; }();
#endif
    return {mach_absolute_time(), (uint64_t)(1e9 * tb.denom / tb.numer)};
}

std::shared_ptr<Surface> Gfx::find(uint32_t id) {
    auto it = surfaces.find(id);
    return it == surfaces.end() ? nullptr : it->second;
}

uint32_t Gfx::allocState(UserClientHost* host) {
    // 32-byte state blocks carved out of one guest page per task.
    auto& sp = statePages[host];
    if (!sp.first || sp.second + 32 > 4096) {
        sp.first = host->map_anywhere ? host->map_anywhere(4096) : 0;
        sp.second = 0;
        if (!sp.first) return 0;
    }
    uint32_t a = sp.first + sp.second;
    sp.second += 32;
    return a;
}

bool Gfx::ensureMapped(Surface& s, UserClientHost* host) {
    if (!host) return false;
#ifdef IOS_USER_SOFT_MMU
    if (!s.wrapped && host->map_object) {
        if (!s.memObj) {
            const uint32_t hp = 0x4000;
            uint32_t px = ((s.allocSize ? s.allocSize : 0x1000) + hp - 1) & ~(hp - 1);
            uint32_t total = px + hp;
            if (s.yuvShadow && total <= kYuvShadowOff) total = kYuvShadowOff + ((s.width * s.height * 4 + hp - 1) & ~(hp - 1));
            else s.yuvShadow = false;
            s.memObj = mem::MemObject::contig(mem::default_pool(), total / 4096);
            if (!s.memObj || !s.memObj->host_ptr()) { s.memObj.reset(); return false; }
            s.hostSize = total;
            s.stateOff = px;
        }
        if (!s.maps.count(host)) {
            uint32_t a = host->map_object(s.memObj, s.hostSize);
#else
    if (!s.wrapped && host->map_shared) {
        if (!s.hostMem) {
            const uint32_t hp = 0x4000;
            uint32_t px = ((s.allocSize ? s.allocSize : 0x1000) + hp - 1) & ~(hp - 1);
            uint32_t total = px + hp;
            if (s.yuvShadow && total <= kYuvShadowOff) total = kYuvShadowOff + ((s.width * s.height * 4 + hp - 1) & ~(hp - 1));
            else s.yuvShadow = false;
            void* p = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (p == MAP_FAILED) return false;
            s.hostMem = std::shared_ptr<uint8_t>((uint8_t*)p, [total](uint8_t* q) { munmap(q, total); });
            s.hostSize = total;
            s.stateOff = px;
        }
        if (!s.maps.count(host)) {
            uint32_t a = host->map_shared(s.hostMem.get(), s.hostSize);
#endif
            if (!a) {
                fprintf(stderr, "[gfx] map_shared FAILED for surface %u (%ux%u hostSize=%u)\n", s.id, s.width, s.height, s.hostSize);
                return false;
            }
            s.maps[host] = a;
            if (cfg.trace) fprintf(stderr, "[gfx] surface %u mapped at 0x%08x (host %p)\n", s.id, a, (void*)host);
        }
        writeState(s);
        return true;
    }
    if (!s.owner) {
        s.owner = host;
        if (!s.address) {
            uint32_t size = (s.allocSize + 0xfff) & ~0xfffu;
            s.address = host->map_anywhere ? host->map_anywhere(size ? size : 0x1000) : 0;
            if (!s.address) { s.owner = nullptr; return false; }
        }
    }
    if (s.owner != host) return false;  // cross-task: README "Open: shared surface memory"
    if (!s.statePtr) s.statePtr = allocState(host);
    writeState(s);
    return true;
}

void Gfx::writeState(Surface& s) {
    uint32_t propSize = 64;
    for (const auto& kv : s.values) propSize += (uint32_t)(kv.first.size() + kv.second.size() + 32);
    uint32_t st[10] = {0, 0, s.seed, s.useCount, 0, 0, s.seed, 0, propSize, 0};
    if (s.hasHost()) { memcpy(s.hostBase() + s.stateOff, st, sizeof st); return; }
    if (!s.owner || !s.statePtr || !s.owner->write) return;
    s.owner->write(s.statePtr, st, sizeof st);
}

void Gfx::fillInfo13(const Surface& s, UserClientHost* host, uint8_t* o) {
    // iOS 13 64-bit IOSurfaceClient reply (0xdd0 = 3536 bytes; copied to client + 0x58).
    // Verified from iOS 13.7 IOSurface.framework getters:
    //   +0x00 u64 addr, +0x08 u64 state, +0x10 u64 allocSize64, +0x18 u32 id, +0x1c u32 allocSize,
    //   +0x20 u32 width, +0x24 u32 height, +0x28 u32 bytesPerRow, +0x2c u32 offset,
    //   +0x30 u32 pixelFormat, +0x38 u32 planeCount, +0x40 u16 bpe, +0x42 u8 elemW, +0x43 u8 elemH.
    //   Planes (up to 32, stride 0x6c from +0x50): +0x00 w, +0x04 h, +0x0c offset, +0x10 bpr,
    //   +0x14 size, +0x18 u16 bpe, +0x1a u8 elemW, +0x1b u8 elemH.
    memset(o, 0, kInfoSize13);
    uint32_t addr = s.address, state = s.statePtr;
    if (s.hasHost()) {
        auto it = s.maps.find(host);
        addr = it == s.maps.end() ? 0 : it->second;
        state = addr ? addr + s.stateOff : 0;
    }
    const bool c64 = !host || host->is64;
    put_addr(o + 0x00, addr, c64);
    put_addr(o + 0x08, state, c64);
    uint64_t a64 = s.allocSize;
    memcpy(o + 0x10, &a64, 8);
    put32(o + 0x18, s.id);
    put32(o + 0x1c, s.allocSize);
    put32(o + 0x20, s.width);
    put32(o + 0x24, s.height);
    put32(o + 0x28, s.bytesPerRow);
    put32(o + 0x2c, s.offset);
    put32(o + 0x30, s.pixelFormat);
    uint32_t np = (uint32_t)std::min<size_t>(s.planes.size(), 32);
    put32(o + 0x38, np);
    uint16_t bpe = s.bytesPerElement;
    memcpy(o + 0x40, &bpe, 2);
    o[0x42] = s.elemW;
    o[0x43] = s.elemH;
    for (uint32_t i = 0; i < np; i++) {
        const auto& p = s.planes[i];
        uint8_t* r = o + 0x50 + 0x6c * i;
        put32(r + 0x00, p.width);
        put32(r + 0x04, p.height);
        put32(r + 0x0c, p.offset);
        put32(r + 0x10, p.bytesPerRow);
        put32(r + 0x14, p.size ? p.size : p.bytesPerRow * p.height);
        memcpy(r + 0x18, &p.bytesPerElement, 2);
        r[0x1a] = p.elemW;
        r[0x1b] = p.elemH;
    }
}

void Gfx::fillInfo(const Surface& s, UserClientHost* host, uint8_t* o) {
    memset(o, 0, kInfoSize);
    uint32_t addr = s.address, state = s.statePtr;
    if (s.hasHost()) {
        auto it = s.maps.find(host);
        addr = it == s.maps.end() ? 0 : it->second;
        state = addr ? addr + s.stateOff : 0;
    }
    if (cfg.v6 && cfg.info_v5) {
        // iOS 5 (9A334 IOSurfaceClient getters, read from guest code: client object = reply - 8): the iOS 6 block
        // without its u64 state pointer at +8. +0 address, +8 id, +0xc alloc size, +0x10 width, +0x14 height,
        // +0x18 bytes per row, +0x1c offset, +0x20 format, +0x28 plane count, +0x30 bpe (u16) / elem w / h,
        // +0x38 state block, 40-byte plane records from +0x40 in the iOS 6 record order (IOSurfaceClientGet*OfPlane,
        // 9A334 and 9B206: +0 state, +8 w, +0xc h, +0x14 offset, +0x18 bpr, +0x20 bpe (u16), +0x22 / +0x23 elem w / h).
        put32(o + 0x00, addr);
        put32(o + 0x08, s.id);
        put32(o + 0x0c, s.allocSize);
        put32(o + 0x10, s.width);
        put32(o + 0x14, s.height);
        put32(o + 0x18, s.bytesPerRow);
        put32(o + 0x1c, s.offset);
        put32(o + 0x20, s.pixelFormat);
        uint16_t bpe5 = s.bytesPerElement;
        memcpy(o + 0x30, &bpe5, 2);
        o[0x32] = s.elemW;
        o[0x33] = s.elemH;
        put32(o + 0x38, state);
        uint32_t np = (uint32_t)std::min<size_t>(s.planes.size(), 8);
        put32(o + 0x28, np);
        for (uint32_t i = 0; i < np; i++) {
            const auto& p = s.planes[i];
            uint8_t* r = o + 0x40 + 40 * i;
            put32(r + 0x00, state);
            put32(r + 0x08, p.width);
            put32(r + 0x0c, p.height);
            put32(r + 0x14, p.offset);
            put32(r + 0x18, p.bytesPerRow);
            memcpy(r + 0x20, &p.bytesPerElement, 2);
            r[0x22] = p.elemW;
            r[0x23] = p.elemH;
        }
        return;
    }
    if (cfg.v6) {
        // iOS 6 IOSurface client reply (client object = reply + 8; getters disassembled from the 10B329 cache).
        const bool c64 = host && host->is64;
        put_addr(o + 0x00, addr, c64);
        put_addr(o + 0x08, state, c64);
        put32(o + 0x10, s.id);
        put32(o + 0x14, s.allocSize);
        put32(o + 0x18, s.width);
        put32(o + 0x1c, s.height);
        put32(o + 0x20, s.bytesPerRow);
        put32(o + 0x24, s.offset);
        put32(o + 0x28, s.pixelFormat);
        uint16_t bpe6 = s.bytesPerElement;
        memcpy(o + 0x38, &bpe6, 2);
        o[0x3a] = s.elemW;
        o[0x3b] = s.elemH;
        // Planes (IOSurfaceClientGet*OfPlane, 10B329): count @0x30, then 40-byte records from 0x48:
        // +0 state block pointer (seed at +8), +8 width, +0xc height, +0x14 offset from base,
        // +0x18 bytes per row, +0x20 bytes per element (u16), +0x22 element width, +0x23 element height.
        uint32_t np = (uint32_t)std::min<size_t>(s.planes.size(), 8);
        put32(o + 0x30, np);
        for (uint32_t i = 0; i < np; i++) {
            const auto& p = s.planes[i];
            uint8_t* r = o + 0x48 + 40 * i;
            put_addr(r + 0x00, state, c64);
            put32(r + 0x08, p.width);
            put32(r + 0x0c, p.height);
            put32(r + 0x14, p.offset);
            put32(r + 0x18, p.bytesPerRow);
            memcpy(r + 0x20, &p.bytesPerElement, 2);
            r[0x22] = p.elemW;
            r[0x23] = p.elemH;
        }
        return;
    }
    put32(o + 0x00, addr);
    put32(o + 0x04, s.id);
    put32(o + 0x08, s.allocSize);
    put32(o + 0x0c, s.width);
    put32(o + 0x10, s.height);
    put32(o + 0x14, s.bytesPerRow);
    put32(o + 0x18, s.offset);
    put32(o + 0x1c, s.pixelFormat);
    uint16_t bpe = s.bytesPerElement;
    memcpy(o + 0x2c, &bpe, 2);
    o[0x2e] = s.elemW;
    o[0x2f] = s.elemH;
    put32(o + 0x30, s.seed);
    put32(o + 0x34, state);
    // Planes (iOS 3.1.3 / 4.2.1 / 4.3.5 IOSurfaceClientGet*OfPlane; client object = reply + 8): count @0x24, 36-byte
    // records from 0x38: +0 state block, +4 width, +8 height, +0x10 offset from base, +0x14 bytes per row,
    // +0x1c bytes per element (u16), +0x1e / +0x1f element width / height.
    uint32_t np = (uint32_t)std::min<size_t>(s.planes.size(), 8);
    put32(o + 0x24, np);
    for (uint32_t i = 0; i < np; i++) {
        const auto& p = s.planes[i];
        uint8_t* r = o + 0x38 + 36 * i;
        put32(r + 0x00, state);
        put32(r + 0x04, p.width);
        put32(r + 0x08, p.height);
        put32(r + 0x10, p.offset);
        put32(r + 0x14, p.bytesPerRow);
        memcpy(r + 0x1c, &p.bytesPerElement, 2);
        r[0x1e] = p.elemW;
        r[0x1f] = p.elemH;
    }
    o[0x4b8] = s.tiled ? 1 : 0;
}

// Convert one row of a surface to 0xAARRGGBB.
static void convertRow(uint32_t fmt, uint16_t bpe, const uint8_t* src, uint32_t* dst, uint32_t n) {
    if (bpe == 2) {  // RGB565 family ('L565', 'S565', ...)
        for (uint32_t i = 0; i < n; i++) {
            uint16_t p = (uint16_t)(src[2 * i] | src[2 * i + 1] << 8);
            uint32_t r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
            dst[i] = 0xff000000u | (r * 255 / 31) << 16 | (g * 255 / 63) << 8 | (b * 255 / 31);
        }
        return;
    }
    if (fmt == 0x41524742 /* 'ARGB' bytes A,R,G,B */) {
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* p = src + 4 * i;
            dst[i] = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
        }
        return;
    }
    if (fmt == 0x62336138 /* 'b3a8' BGR10_XR_sRGB */ || fmt == 0x77333072 /* 'w30r' BGR10_XR */ || fmt == 0x52313061 /* 'R10a' */ || fmt == 0x6c313072 /* 'l10r' */) {
        // Apple 10-bit extended range (BGR10_XR): 10 bits/ch, 0.0 = 384, 1.0 = 894 (range 510).
        auto xr10 = [](int v) -> uint32_t {
            int c = (v - 384) * 255 / 510;
            return (uint32_t)(c < 0 ? 0 : c > 255 ? 255 : c);
        };
        for (uint32_t i = 0; i < n; i++) {
            uint32_t p = get32(src + 4 * i);
            uint32_t b = xr10((int)(p & 0x3ffu));
            uint32_t g = xr10((int)((p >> 10) & 0x3ffu));
            uint32_t r = xr10((int)((p >> 20) & 0x3ffu));
            dst[i] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
        return;
    }
    if (bpe == 8 && (fmt == 0x77343061 /* 'w40a' BGRA10_XR */ || fmt == 0x62343061 /* 'b40a' */)) {
        auto xr10 = [](int v) -> uint32_t {
            int c = (v - 384) * 255 / 510;
            return (uint32_t)(c < 0 ? 0 : c > 255 ? 255 : c);
        };
        for (uint32_t i = 0; i < n; i++) {
            uint16_t ch[4];
            memcpy(ch, src + 8 * i, 8);
            uint32_t b = xr10((int)(ch[0] >> 6));
            uint32_t g = xr10((int)(ch[1] >> 6));
            uint32_t r = xr10((int)(ch[2] >> 6));
            uint32_t a = xr10((int)(ch[3] >> 6));
            dst[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        return;
    }
    if (bpe == 8 && fmt == 0x52476841 /* 'RGhA' RGBA16Float */) {
        auto f16u8 = [](uint16_t h) -> uint32_t {
            int s = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff;
            if (s || e == 0) return 0;
            if (e >= 15) return 255;
            float v = ldexpf((float)(1024 + m) / 1024.0f, e - 15);
            int c = (int)(v * 255.0f + 0.5f);
            return (uint32_t)(c < 0 ? 0 : c > 255 ? 255 : c);
        };
        for (uint32_t i = 0; i < n; i++) {
            uint16_t ch[4];
            memcpy(ch, src + 8 * i, 8);
            uint32_t r = f16u8(ch[0]), g = f16u8(ch[1]), b = f16u8(ch[2]), a = f16u8(ch[3]);
            dst[i] = (a << 24) | (r << 16) | (g << 8) | b;
        }
        return;
    }
    memcpy(dst, src, n * 4);  // 'BGRA' and anything else 32-bit
}

// An upper layer's 1:1 row, premultiplied "over" an opaque row: the same pixels as the per-pixel loop in
// composeLayers (a == 255 gives p, a == 0 gives d), branch-free so the compiler vectorizes it.
// (t + 1 + (t >> 8)) >> 8 == t / 255 for every t <= 255 * 255 (checked exhaustively).
static void blendOverRow(uint32_t* o, const uint32_t* src, int n) {
    for (int x = 0; x < n; x++) {
        const uint32_t p = src[x], d = o[x], ia = 255 - (p >> 24);
        const uint32_t tr = ((d >> 16) & 255) * ia, tg = ((d >> 8) & 255) * ia, tb = (d & 255) * ia;
        const uint32_t r = ((p >> 16) & 255) + ((tr + 1 + (tr >> 8)) >> 8);
        const uint32_t g = ((p >> 8) & 255) + ((tg + 1 + (tg >> 8)) >> 8);
        const uint32_t b = (p & 255) + ((tb + 1 + (tb >> 8)) >> 8);
        o[x] = 0xff000000u | std::min(r, 255u) << 16 | std::min(g, 255u) << 8 | std::min(b, 255u);
    }
}

// One NV12 row (luma bytes + interleaved CbCr for the same 2-pixel pairs) to 0xAARRGGBB, BT.601.
// `skip` = pixels of the read row before the first wanted one (0 or 1).
static void nv12Row(bool full, const uint8_t* yr, const uint8_t* cr, int skip, uint32_t* dst, int n) {
    for (int i = 0; i < n; i++) {
        int x = i + skip;
        int Y = yr[x], Cb = cr[x & ~1] - 128, Cr = cr[(x & ~1) + 1] - 128;
        int c = full ? Y * 256 : (Y - 16) * 298;  // 8.8 fixed point
        int r, g, b;
        if (full) { r = c + 359 * Cr; g = c - 88 * Cb - 183 * Cr; b = c + 454 * Cb; }
        else { r = c + 409 * Cr; g = c - 100 * Cb - 208 * Cr; b = c + 516 * Cb; }
        r = std::clamp((r + 128) >> 8, 0, 255); g = std::clamp((g + 128) >> 8, 0, 255); b = std::clamp((b + 128) >> 8, 0, 255);
        dst[i] = 0xff000000u | (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
    }
}

void Gfx::dropHost(UserClientHost* host) {
    std::lock_guard<std::mutex> lk(mu);
    statePages.erase(host);
    for (auto it = surfaces.begin(); it != surfaces.end();) {
        Surface& s = *it->second;
        if (s.hasHost()) {
            // Shared surfaces outlive the connection that made them while other tasks map them
            // (apps hand surfaces to the render server). The guest view stays mapped: the task may
            // still draw into it, and gles keeps host pointers into it.
            s.maps.erase(host);
            ++it;
            continue;
        }
        if (s.owner == host) {
            if (s.id == 1) { s.owner = nullptr; s.address = 0; s.statePtr = 0; ++it; }  // re-backed on next lookup
            else it = surfaces.erase(it);
        } else {
            ++it;
        }
    }
}

uint32_t paceSerial(const Surface& s) {
    if (uint32_t t = perf::pace_tag_get(s.id)) return t;
    for (auto& [h, va] : s.maps)
        if (uint32_t x = perf::pace_lookup(va, s.width, s.height)) return x;
    return s.address ? perf::pace_lookup(s.address, s.width, s.height) : 0;
}

void Gfx::composeAndPresent(const uint8_t* sw, size_t n) {
    perf::swap_begin();
#ifndef IOS_USER_COOPERATIVE
    kern::qos::note_swap();   // R5b: the composing task (backboardd / SpringBoard) goes user-interactive
#endif
    // Bit L of +0x70 = layer L is specified by this swap (surface id 0 takes it off screen); layers not
    // named keep their previous surface and rects. Bit 31 = background color specified.
    // iOS 7 (312 bytes): two u64 times, then +24 swap id, +28 four layer ids, +44 src rects, +108 rects,
    // +172 two words per layer, +204 dst rects, +268 mask, +276 bg (read from backboardd's blocks).
    // iOS 8 (448 bytes): the iOS 7 block from +24 on moved down by 136 (swap id +160, ids +164, src +180,
    // dst +340, mask +404, bg +412).
    // iOS 13 (632 bytes, decoded from IOMobileFramebufferSwapSetLayer):
    //   +0x40 swap id, +0x44 (68) three layer ids, +0x50 (80) src rects, +0x98 (152) dst rects,
    //   +0xc8 (200) mask, +0xd0 (208) bg, +0xd8 (216) rot[3].
    const bool v13 = n >= 632;
    const bool v7 = !v13 && n >= 312;
    const uint32_t d8 = n >= 448 ? 136 : 0;
    const bool sw6 = cfg.v6 || cfg.swap_v6;
    const uint32_t mask = get32(sw + (v13 ? 0xc8 : v7 ? 268 + d8 : sw6 ? 184 : 0x70));
    const uint32_t idOff = v13 ? 0x44 : v7 ? 28 + d8 : 0x04;
    const uint32_t srcOff = v13 ? 0x50 : v7 ? 44 + d8 : 0x10;
    const uint32_t dstOff = v13 ? 0x98 : v7 ? 204 + d8 : sw6 ? 136 : 0x40;
    const uint32_t bgOff = v13 ? 0xd0 : v7 ? 276 + d8 : sw6 ? 192 : 0x78;
    if (cfg.trace)
        fprintf(stderr, "[gfx] swap mask 0x%x ids %u %u %u L0 src %d,%d %dx%d dst %d,%d %dx%d bg 0x%x\n", mask, get32(sw + idOff), get32(sw + idOff + 4),
                get32(sw + idOff + 8), (int)get32(sw + srcOff), (int)get32(sw + srcOff + 4), (int)get32(sw + srcOff + 8), (int)get32(sw + srcOff + 12),
                (int)get32(sw + dstOff), (int)get32(sw + dstOff + 4), (int)get32(sw + dstOff + 8), (int)get32(sw + dstOff + 12), get32(sw + bgOff));
    Layer cur[3];
    uint32_t bg;
    {
        std::lock_guard<std::mutex> lk(screenMu);
        for (int L = 0; L < 3; L++) {
            if (!(mask & (1u << L))) continue;
            layers[L].id = get32(sw + idOff + 4 * L);
            for (int i = 0; i < 4; i++) {
                layers[L].src[i] = (int32_t)get32(sw + srcOff + 16 * L + 4 * i);
                layers[L].dst[i] = (int32_t)get32(sw + dstOff + 16 * L + 4 * i);
            }
            // iOS 5/6 216-byte block: +200 + 4L = the layer's turn. IOMobileFramebufferSwapSetLayer (10B329, 9A334,
            // 9B206) stores 3 for transform 4 (90 degrees), 1 for transform 7 (270), else 0 (the 3GS camera preview
            // asks for 4). iOS 4.3's block (swap_v6 alone) keeps something else there.
            layers[L].rot = cfg.v6 && !v7 && !v13 && n >= 212 ? get32(sw + 200 + 4 * L) : 0;
            if (layers[L].rot != 1 && layers[L].rot != 3) layers[L].rot = 0;
        }
        if (mask & 0x80000000u) bgColor = get32(sw + bgOff) | 0xff000000u;
        for (int L = 0; L < 3; L++) cur[L] = layers[L];
        bg = bgColor;
    }
    if (cfg.sync_surface) {   // lazy GL flush: the swapped surfaces' last frame into memory, once
        // Shared surfaces: every task's mapping (the hook acts only on the caller's own GL contexts).
        uint32_t addr[12];
        int na = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int L = 0; L < 3; L++) {
                auto p = cur[L].id ? find(cur[L].id) : nullptr;
                if (!p) continue;
                if (p->address && na < 12) addr[na++] = p->address;
                for (auto& m : p->maps) if (m.second && na < 12) addr[na++] = m.second;
            }
        }
        for (int i = 0; i < na; i++) cfg.sync_surface(addr[i]);
    }
    if (scan_) {   // P1: pixels at the deferred scanout; compose_ms / present_ms then read ~0
        bool hostOnly = true;
        {
            std::lock_guard<std::mutex> lk(mu);
            for (int L = 0; L < 3 && hostOnly; L++)
                if (cur[L].id) { auto p = find(cur[L].id); if (p && !p->hasHost()) hostOnly = false; }
        }
        if (!hostOnly) { scan_->sync(this, cur, bg); return; }
        scan_->submit(cur, bg);
        perf::swap_composed();
        perf::swap_presented();
        return;
    }
    composeLayers(cur, bg, true);
}

std::atomic<bool> display_dark{false};

void y420_shadow(uint32_t id) {
    Gfx* g = g_current.load();
    if (!g) return;
    std::shared_ptr<Surface> s;
    {
        std::lock_guard<std::mutex> lk(g->mu);
        s = g->find(id);
    }
    if (!s || !s->yuvShadow || !s->hasHost() || s->planes.size() < 3) return;
    const auto &Y = s->planes[0], &U = s->planes[1], &V = s->planes[2];
    const uint32_t w = s->width, h = s->height;
    if (!w || !h || w > Y.bytesPerRow || (w + 1) / 2 > U.bytesPerRow || (w + 1) / 2 > V.bytesPerRow ||
        (uint64_t)Y.offset + (uint64_t)Y.bytesPerRow * h > s->stateOff ||
        (uint64_t)U.offset + (uint64_t)U.bytesPerRow * ((h + 1) / 2) > s->stateOff ||
        (uint64_t)V.offset + (uint64_t)V.bytesPerRow * ((h + 1) / 2) > s->stateOff ||
        (uint64_t)kYuvShadowOff + (uint64_t)w * h * 4 > s->hostSize)
        return;
    uint8_t* base = s->hostBase();
    // BT.601 video range, as transferCsc (gfx/register.cpp).
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t* yp = base + Y.offset + (size_t)y * Y.bytesPerRow;
        const uint8_t* up = base + U.offset + (size_t)(y / 2) * U.bytesPerRow;
        const uint8_t* vp = base + V.offset + (size_t)(y / 2) * V.bytesPerRow;
        uint8_t* o = base + kYuvShadowOff + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            int c = ((int)yp[x] - 16) * 298, d = (int)up[x / 2] - 128, e = (int)vp[x / 2] - 128;
            int r = (c + 409 * e + 128) >> 8, gg = (c - 100 * d - 208 * e + 128) >> 8, b = (c + 516 * d + 128) >> 8;
            o[4 * x] = (uint8_t)std::clamp(b, 0, 255);
            o[4 * x + 1] = (uint8_t)std::clamp(gg, 0, 255);
            o[4 * x + 2] = (uint8_t)std::clamp(r, 0, 255);
            o[4 * x + 3] = 0xff;
        }
    }
}

void Gfx::composeLayers(const Layer* cur, uint32_t bg, bool timed) {
    uint32_t paceMax = 0;   // [pace]: newest game frame among the composed layers
    static const Layer kNone[3] = {};
    if (display_dark.load(std::memory_order_relaxed)) cur = kNone, bg = 0xff000000u;
    // Direct present: one opaque full-screen BGRA layer (a game, or the render server's framebuffer) whose pixels
    // are host memory goes to the display as is, with no fill, row copy or conversion (every display path ignores
    // alpha). Anything else (other layers on, scaling, wrapped surfaces, other formats, iPhone OS 1.x scanout)
    // composes below. PURPLISH_COMPOSE_FAST=0 turns it off; PURPLISH_COMPOSE_VERIFY=1 composes too and compares.
    static const bool kFast = [] { const char* e = getenv("PURPLISH_COMPOSE_FAST"); return !e || atoi(e) != 0; }();
    static const bool kVerify = [] { const char* e = getenv("PURPLISH_COMPOSE_VERIFY"); return e && atoi(e) != 0; }();
    static std::atomic<uint64_t> nDirect{0}, nComposed{0}, nMismatch{0};
    Surface direct;   // holds the surface's host memory until the present returns
    const uint32_t* directPx = nullptr;
    const char* why = "off";
    if (kFast && !cfg.v1 && !cfg.trace && !display_dark.load(std::memory_order_relaxed)) {
        const Layer& l = cur[0];
        const int W = (int)cfg.width, H = (int)cfg.height;
        if (!l.id || cur[1].id || cur[2].id) why = "layers";
        else if (l.src[0] || l.src[1] || l.src[2] != W || l.src[3] != H || l.dst[0] || l.dst[1] || l.dst[2] != W || l.dst[3] != H) why = "rect";
        else {
            std::lock_guard<std::mutex> lk(mu);
            auto p = find(l.id);
            if (!p) why = "gone";
            else if (!p->hasHost()) why = "wrapped";
            else if ((p->bytesPerElement ? p->bytesPerElement : 4) != 4 || p->pixelFormat == 0x41524742u || !p->planes.empty() || p->yuvShadow) why = "format";
            else if (p->width != (uint32_t)W || p->bytesPerRow != (uint32_t)W * 4 || p->height < (uint32_t)H) why = "size";
            else if ((uint64_t)p->offset + (uint64_t)p->bytesPerRow * (uint64_t)H > p->stateOff) why = "bounds";
            else { direct = *p; why = nullptr; }
        }
        if (!why) directPx = reinterpret_cast<const uint32_t*>(direct.hostBase() + direct.offset);
    }
    if (directPx && !kVerify) {
        if (perf::on) { perf::pace_note(2, (uint32_t)(cur[0].id & 0xffffff)); perf::pace_swap_slow(paceSerial(direct)); }
        if (timed) perf::swap_composed();
        {
            std::lock_guard<std::mutex> lk(screenMu);
            frames++;
            if (cfg.present) cfg.present(directPx, cfg.width, cfg.height);
        }
        if (timed) perf::swap_presented();
        const uint64_t k = ++nDirect;
        if ((k & (k - 1)) == 0 && k >= 64) fprintf(stderr, "[gfx] direct present: %llu frames, composed %llu\n", (unsigned long long)k, (unsigned long long)nComposed.load());
        return;
    }
    {
        static std::atomic<uint64_t> nWhy[8];
        static const char* const kWhy[8] = {"off", "layers", "rect", "gone", "wrapped", "format", "size", "bounds"};
        int wi = 0;
        for (int i = 0; i < 8; i++) if (why && !strcmp(why, kWhy[i])) wi = i;
        if (why) nWhy[wi]++;
        const uint64_t k = ++nComposed;
        if ((k & (k - 1)) == 0 && k >= 64) {
            char b[160]; int o = 0;
            for (int i = 0; i < 8; i++) if (nWhy[i]) o += snprintf(b + o, sizeof b - o, " %s %llu", kWhy[i], (unsigned long long)nWhy[i].load());
            if (!o) b[0] = 0;
            fprintf(stderr, "[gfx] composed: %llu frames (why:%s), direct %llu; layers now %u/%u/%u\n", (unsigned long long)k, b,
                    (unsigned long long)nDirect.load(), cur[0].id, cur[1].id, cur[2].id);
        }
    }
    // Reuse the previous frame's buffer (2.4 MB at 640x960): a fresh vector every compose was a large
    // allocation plus zero-filled page faults 60 times a second.
    std::vector<uint32_t> out;
    {
        std::lock_guard<std::mutex> lk(screenMu);
        out.swap(composeSpare_);
    }
    out.assign((size_t)cfg.width * cfg.height, bg);
    std::vector<uint8_t> row;
    std::vector<uint32_t> conv;
    // Z order 0, 2, 1: during a movie the render server puts the video on layer 2 and the UI (movie
    // controls, alpha) on layer 1, with layer 0 off (3.1.3 and 6.1.3 swap traces); the UI goes on top.
    static const int kOrder[3] = {0, 2, 1};
    for (int L : kOrder) {
        uint32_t id = cur[L].id;
        if (!id) continue;
        int sx = cur[L].src[0], sy = cur[L].src[1], sW = cur[L].src[2], sH = cur[L].src[3];
        int dx = cur[L].dst[0], dy = cur[L].dst[1], dW = cur[L].dst[2], dH = cur[L].dst[3];
        Surface s;
        {
            std::lock_guard<std::mutex> lk(mu);
            auto p = find(id);
            if (!p) continue;
            s = *p;
        }
        if (sW <= 0 || sH <= 0 || dW <= 0 || dH <= 0) continue;
        if (!s.hasHost() && (!s.owner || !s.owner->read || !s.address)) continue;
        if (perf::on) { paceMax = std::max(paceMax, paceSerial(s)); perf::pace_note(2, (uint32_t)L << 24 | (id & 0xffffff)); }
        auto readSrc = [&](uint32_t off, void* dst, size_t n) {
            if (s.hasHost()) {
                if ((uint64_t)off + n > s.stateOff) return false;
                memcpy(dst, s.hostBase() + off, n);
                return true;
            }
            return s.owner->read(s.address + off, dst, n);
        };
        uint32_t bpe = s.bytesPerElement ? s.bytesPerElement : 4;
        const bool fullRange = s.pixelFormat == 0x34323066;  // '420f'; '420v' is video range
        const bool nv12 = (s.pixelFormat == 0x34323076 || fullRange) && s.planes.size() >= 2;
        const bool y420 = s.pixelFormat == 0x79343230 && s.planes.size() >= 3;  // 'y420' (iPhone OS 1-3 decoder output)
        row.resize((size_t)sW * bpe);
        conv.resize(sW);
        int lastSrcY = -1;
        uint64_t lnz = 0, lal = 0;
        // Source row syy (columns sx..sx+sW) into conv as BGRA; false = unreadable.
        auto loadRow = [&](int syy) -> bool {
            if (syy == lastSrcY) return true;
            if (nv12) {
                // Bi-planar 4:2:0 (video overlay layer, e.g. a movie): luma row + shared CbCr row -> BGRA.
                const auto& Y = s.planes[0];
                const auto& C = s.planes[1];
                int x0 = sx & ~1, n = std::min<int>(sW + (sx - x0) + 1, (int)Y.width - x0);
                if (n <= 0) return false;
                row.resize((size_t)n * 2);
                if (!readSrc(Y.offset + (uint32_t)syy * Y.bytesPerRow + (uint32_t)x0, row.data(), (size_t)n)) return false;
                if (!readSrc(C.offset + (uint32_t)(syy / 2) * C.bytesPerRow + (uint32_t)x0, row.data() + n, (size_t)((n + 1) & ~1)))
                    return false;
                nv12Row(fullRange, row.data(), row.data() + n, sx - x0, conv.data(), sW);
            } else if (y420) {
                // Planar 4:2:0: luma row + half-width Cb and Cr rows, interleaved into an NV12 row (video range).
                const auto& Y = s.planes[0];
                const auto& B = s.planes[1];
                const auto& R = s.planes[2];
                int x0 = sx & ~1, n = std::min<int>(sW + (sx - x0) + 1, (int)Y.width - x0);
                if (n <= 0) return false;
                int h = (n + 1) / 2;
                row.resize((size_t)n + 4 * (size_t)h);
                uint8_t *cb = row.data() + n + 2 * h, *cr = cb + h;
                if (!readSrc(Y.offset + (uint32_t)syy * Y.bytesPerRow + (uint32_t)x0, row.data(), (size_t)n)) return false;
                if (!readSrc(B.offset + (uint32_t)(syy / 2) * B.bytesPerRow + (uint32_t)x0 / 2, cb, (size_t)h)) return false;
                if (!readSrc(R.offset + (uint32_t)(syy / 2) * R.bytesPerRow + (uint32_t)x0 / 2, cr, (size_t)h)) return false;
                uint8_t* il = row.data() + n;
                for (int i = 0; i < h; i++) { il[2 * i] = cb[i]; il[2 * i + 1] = cr[i]; }
                nv12Row(false, row.data(), il, sx - x0, conv.data(), sW);
            } else {
                row.resize((size_t)sW * bpe);
                uint32_t a = s.offset + (uint32_t)syy * s.bytesPerRow + (uint32_t)sx * bpe;
                if (!readSrc(a, row.data(), row.size())) return false;
                convertRow(s.pixelFormat, (uint16_t)bpe, row.data(), conv.data(), sW);
                if (cfg.trace) for (int i = 0; i < sW; i++) { if (conv[i] & 0xffffff) lnz++; if (conv[i] >> 24) lal++; }
            }
            lastSrcY = syy;
            return true;
        };
        // Premultiplied "over" for upper layers; the bottom layer is opaque.
        auto put = [&](uint32_t* o, uint32_t p) {
            if (L == 0) { *o = p | 0xff000000u; return; }
            uint32_t a = p >> 24;
            if (a == 255) { *o = p; return; }
            uint32_t d = *o, ia = 255 - a;
            uint32_t r = ((p >> 16) & 255) + ((d >> 16) & 255) * ia / 255;
            uint32_t g = ((p >> 8) & 255) + ((d >> 8) & 255) * ia / 255;
            uint32_t b = (p & 255) + (d & 255) * ia / 255;
            *o = 0xff000000u | std::min(r, 255u) << 16 | std::min(g, 255u) << 8 | std::min(b, 255u);
        };
        if (cur[L].rot) {
            // Turned layer (IOMobileFramebufferSwapSetLayer transform 4 or 7: the 3GS camera preview, a landscape
            // surface on a portrait rect): dst columns walk source rows, dst rows walk source columns.
            // rot 3 = 90 degrees clockwise (source top row -> right edge), 1 = counter-clockwise.
            const bool cw = cur[L].rot == 3;
            std::vector<uint32_t> img((size_t)sW * sH);
            bool ok = true;
            for (int r = 0; r < sH && ok; r++) {
                int syy = sy + r;
                if (syy < 0 || syy >= (int)s.height || !loadRow(syy)) { ok = false; break; }
                memcpy(&img[(size_t)r * sW], conv.data(), (size_t)sW * 4);
            }
            if (!ok) continue;
            for (int y = 0; y < dH; y++) {
                int oy = dy + y;
                if (oy < 0 || oy >= (int)cfg.height) continue;
                int c = (int)((int64_t)y * sW / dH);
                if (!cw) c = sW - 1 - c;
                uint32_t* o = &out[(size_t)oy * cfg.width];
                for (int x = 0; x < dW; x++) {
                    int ox = dx + x;
                    if (ox < 0 || ox >= (int)cfg.width) continue;
                    int r = (int)((int64_t)x * sH / dW);
                    if (cw) r = sH - 1 - r;
                    put(&o[ox], img[(size_t)r * sW + c]);
                }
            }
            continue;
        }
        for (int y = 0; y < dH; y++) {
            int oy = dy + y;
            if (oy < 0 || oy >= (int)cfg.height) continue;
            int syy = sy + (int)((int64_t)y * sH / dH);
            if (syy < 0 || syy >= (int)s.height) continue;
            if (!loadRow(syy)) break;
            uint32_t* o = &out[(size_t)oy * cfg.width];
            const bool unscaled = sW == dW;
            if (unscaled && L == 0 && dx >= 0 && dx + dW <= (int)cfg.width) {   // opaque bottom layer, 1:1
                for (int x = 0; x < dW; x++) o[dx + x] = conv[x] | 0xff000000u;
                continue;
            }
            if (unscaled && L != 0 && dx >= 0 && dx + dW <= (int)cfg.width) {   // upper layer, 1:1, on screen
                blendOverRow(o + dx, conv.data(), dW);
                continue;
            }
            for (int x = 0; x < dW; x++) {
                int ox = dx + x;
                if (ox < 0 || ox >= (int)cfg.width) continue;
                put(&o[ox], conv[unscaled ? x : (int)((int64_t)x * sW / dW)]);
            }
        }
        static std::atomic<unsigned> layerTraceCount{0};   // trace: every 25th layer composite
        if (cfg.trace && layerTraceCount.fetch_add(1, std::memory_order_relaxed) % 25 == 0) { fprintf(stderr, "[gfx] layer %d surface %u fmt %08x bpe %u: nonblack px %llu alpha px %llu\n", L, id, s.pixelFormat, bpe, (unsigned long long)lnz, (unsigned long long)lal); }
    }
    if (timed) perf::swap_composed();
    if (perf::on) perf::pace_swap_slow(paceMax);
    if (directPx) {   // PURPLISH_COMPOSE_VERIFY: the composed frame against the direct pixels (RGB)
        size_t bad = 0;
        for (size_t i = 0, n = (size_t)cfg.width * cfg.height; i < n; i++) bad += ((out[i] ^ directPx[i]) & 0xffffffu) != 0;
        if (bad && nMismatch++ < 8) fprintf(stderr, "[gfx] compose verify: %zu pixels differ\n", bad);
        const uint64_t k = nDirect++;
        if ((k & (k - 1)) == 0 && k >= 64) fprintf(stderr, "[gfx] compose verify: %llu frames, %llu mismatched\n", (unsigned long long)k, (unsigned long long)nMismatch.load());
    }
    std::lock_guard<std::mutex> lk(screenMu);
    // The 1.x scanout thread composes every refresh: an unchanged frame is not presented again (on the
    // iPhone host each present cost a main-queue copy and upload, 60 times a second while idle).
    if (!timed && cfg.v1 && out == screen) { composeSpare_.swap(out); return; }
    screen.swap(out);
    composeSpare_.swap(out);
    frames++;
    if (cfg.present) cfg.present(screen.data(), cfg.width, cfg.height);
    if (timed) perf::swap_presented();
}

}  // namespace gfx
