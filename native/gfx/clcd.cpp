// AppleCLCD user client (IOMobileFramebuffer.framework). CONTRACTS.md has the table and the swap block.
#include <algorithm>
#include <atomic>
#include <functional>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <thread>
#include <vector>
#ifdef __APPLE__
#include <pthread.h>
#endif

#include "gfx.h"
#include "host/perf.h"
#include "kern/qos.h"
#include "kern/timerq.h"
#include "profile/profile.h"

namespace gfx {
double vsync_cap_for(int pid);   // below: set_vsync_cap
namespace {

struct ClcdClient : UserClient {
    std::shared_ptr<Gfx> g;
    uint32_t swapId = 2;  // first SwapBegin returns 3, as on the device
    uint32_t debugFlags = 0;
    uint8_t gamma[3072] = {};

    // vsync: the thread owns `vs` (shared), so the client can be destroyed while a send is in flight
    // (the destructor never joins: it may run under the IPC lock that send_async itself needs).
    struct VState {
        std::mutex mu;
        std::condition_variable cv;
        bool notifyPortSet = false, stop = false, running = false;
        uint32_t notifyType = 0;      // 0 on iOS <= 12, 5 on iOS 13 (IOMobileFramebufferEnableVSyncNotifications)
        uint64_t cb = 0, refcon = 0;  // guest callback + refcon from selector 9/72 (0 = disarmed); >= 4 GB: 64-bit client
        uint64_t count = 0;
        uint64_t tickSeq = 0, tickNs = 0;  // host display-link ticks (purplish_host_vsync), steady ns
        uint64_t tickNo = 0;               // process-wide number of the last host tick (capped clients take every Nth)
        char who[64] = "?";                // pid.exe of the thread that armed vsync (perf [vsync] lines)
        std::function<void(uint32_t, int32_t, const void*, size_t)> send;  // copy of host->send_async
    };
    std::shared_ptr<VState> vs = std::make_shared<VState>();

    explicit ClcdClient(std::shared_ptr<Gfx> gg) : g(std::move(gg)) {
        for (int i = 0; i < 3072; i++) gamma[i] = (uint8_t)(i & 0xff);
    }
    ~ClcdClient() override {
        std::lock_guard<std::mutex> lk(vs->mu);
        vs->stop = true;
        vs->cv.notify_all();
    }

    void setNotificationPort(uint32_t type) override {
        if (type != 0 && type != 5) return;  // 0 = vsync (iOS <= 12), 5 = vsync (iOS 13); 1 = hot plug, 2/4 = CRC
        std::lock_guard<std::mutex> lk(vs->mu);
        vs->notifyPortSet = true;
        vs->notifyType = type;
        vs->cv.notify_all();
    }

    // One vsync message body (after mach_msg_header_t; msgh_id 53). See CONTRACTS.md "Vsync notification".
    // Returns the body size: 68 (32-bit client) or 124 (64-bit: OSNotificationHeader64 with io_user_reference_t
    // refs[8], then result and six u64 args; xnu IOUserClient::_sendAsyncResult64 msg64, pack(4)).
    // The six args are the 32-bit message's halves, one per io_user_reference_t: the arm64 IOMobileFramebuffer
    // callout (7.1.2, 0x18773a868) rebuilds each value as args[2k] | args[2k+1] << 32.
    static size_t buildVsync(uint8_t* b, uint64_t cb, uint64_t refcon, uint64_t count, uint64_t ts, uint64_t period) {
        if (cb >> 32) {   // a 64-bit task's callbacks are window addresses (kern/abi64.h)
            memset(b, 0, 124);
            uint32_t hdr[2] = {0x34, 150};   // content size: result + 6 u64 args; kIOAsyncCompletionNotificationType
            memcpy(b, hdr, 8);
            memcpy(b + 8 + 8, &cb, 8);       // reference[1]: callout
            memcpy(b + 8 + 16, &refcon, 8);  // reference[2]: refcon
            uint64_t args[6] = {(uint32_t)count, count >> 32, (uint32_t)ts, ts >> 32, (uint32_t)period, period >> 32};
            memcpy(b + 76, args, 48);        // result (0) at 72
            return 124;
        }
        uint32_t w[17] = {};
        w[0] = 0x1c;   // content size: result + 6 args
        w[1] = 150;    // kIOAsyncCompletionNotificationType
        w[2] = 0;      // ref[0]: kernel cookie, unused by the guest
        w[3] = (uint32_t)cb;     // ref[1]: kIOAsyncCalloutFuncIndex
        w[4] = (uint32_t)refcon; // ref[2]: kIOAsyncCalloutRefconIndex
        w[10] = 0;     // result
        w[11] = (uint32_t)count; w[12] = (uint32_t)(count >> 32);   // A: frame counter
        w[13] = (uint32_t)ts;    w[14] = (uint32_t)(ts >> 32);      // B: vblank host time
        w[15] = (uint32_t)period; w[16] = (uint32_t)(period >> 32); // C: frame period (ticks)
        memcpy(b, w, 68);
        return 68;
    }

    // PURPLISH_VSYNC_STAMP (Mac also IOSUSER_VSYNC_STAMP): 1 (default) = the message carries the tick's own
    // time (the display-link tick, or the timer's due time on a process-wide grid shared by every client),
    // converted to guest mach time; 0 = the time the vsync thread got round to sending (wake jitter becomes
    // animation-time jitter in the guest's CoreAnimation).
    static bool vsyncStampOn() {
        static const bool on = [] {
            const char* e = getenv("PURPLISH_VSYNC_STAMP");
            if (!e) e = getenv("IOSUSER_VSYNC_STAMP");
            return !e || atoi(e) != 0;
        }();
        return on;
    }
#ifdef IOS_USER_COOPERATIVE
    // ios-web: no host threads. The loop below is one scheduler timer that re-arms itself every
    // period (missed periods are skipped after a long sleep, not replayed in a burst).
    static void startVsyncTimer(std::shared_ptr<VState> v, std::shared_ptr<Gfx> g) {
        const uint64_t period = (uint64_t)(1e9 / g->cfg.vsyncHz);
        const uint64_t t0 = kern::timerq::steady_ns();
        kern::timerq::run_at(t0 + period, [] { return kern::timerq::steady_ns(); }, [v, g, period](uint64_t dl) -> uint64_t {
            uint64_t cb, rc;
            uint64_t n;
            std::function<void(uint32_t, int32_t, const void*, size_t)> send;
            {
                std::lock_guard<std::mutex> lk(v->mu);
                if (v->stop) return 0;
                cb = v->cb; rc = v->refcon;
                send = v->send;
                n = (cb && v->notifyPortSet) ? ++v->count : 0;
            }
            if (n && send) {
                perf::vsync_sent(dl);
                auto [ts, tps] = g->now();
                uint64_t sent = kern::timerq::steady_ns(), late = sent > dl ? sent - dl : 0;
                if (vsyncStampOn() && late < 1000000000ull) {   // stamp with the tick's own time
                    uint64_t lt = (uint64_t)((double)late * (double)tps / 1e9);
                    ts = ts > lt ? ts - lt : 0;
                }
                uint8_t body[124];
                size_t bn = buildVsync(body, cb, rc, n, ts, (uint64_t)(tps / g->cfg.vsyncHz));
                uint32_t nt = 0;
                { std::lock_guard<std::mutex> lk(v->mu); nt = v->notifyType; }
                send(nt, 53 /* kOSNotificationMessageID */, body, bn);
            }
            uint64_t now = kern::timerq::steady_ns(), next = dl + period;
            if (next <= now) next += ((now - next) / period + 1) * period;
            return next;
        });
    }
#else
    static bool hostVsyncOn() {
        static const bool on = [] { const char* e = getenv("PURPLISH_HOSTVSYNC"); return !e || atoi(e) != 0; }();
        return on;
    }
    struct TickReg {
        std::mutex mu;
        std::vector<std::weak_ptr<VState>> vs;
    };
    static TickReg& tickReg() { static TickReg* r = new TickReg; return *r; }   // never destroyed (exit races)
    static inline uint64_t g_tickNo = 0;   // host ticks so far (under TickReg::mu): one phase for every capped client
    static void registerTicks(const std::shared_ptr<VState>& v) {
        std::lock_guard<std::mutex> lk(tickReg().mu);
        tickReg().vs.push_back(v);
    }
    // Main thread (display link): hand the tick to every vsync loop. Locks are held for a few stores only.
    static void hostTick(uint64_t ts_ns) {
        TickReg& r = tickReg();
        std::lock_guard<std::mutex> lk(r.mu);
        const uint64_t no = ++g_tickNo;
        for (size_t i = 0; i < r.vs.size();) {
            auto v = r.vs[i].lock();
            if (!v) { r.vs[i] = r.vs.back(); r.vs.pop_back(); continue; }
            {
                std::lock_guard<std::mutex> vl(v->mu);
                v->tickSeq++;
                v->tickNs = ts_ns;
                v->tickNo = no;
            }
            v->cv.notify_all();
            i++;
        }
    }
    // Vsync source: the host display link when there is one (iOS app: purplish_host_vsync, main thread, only
    // stores the tick and notifies), else a timer at cfg.vsyncHz. A watchdog (2.5 periods without a tick)
    // falls back to the timer: app inactive or in the background, headless, Mac. PURPLISH_HOSTVSYNC=0: timer only.
    // Measured on the iPhone 16 Pro (perf-flow.script): missed host ticks -49%, 17-25 ms swap gaps -60%.
    static void vsyncLoop(std::shared_ptr<VState> v, std::shared_ptr<Gfx> g) {
        kern::qos::host_thread_ui("vsync");   // R5b: host-only thread, raised from the start when PURPLISH_QOS_RAISE is on
        using clk = std::chrono::steady_clock;
        // hz: this client's rate = the panel rate (vsync_hz) or its cap (set_vsync_cap, rechecked every 0.25 s).
        // div: a capped client takes every div-th host tick.
        const int pid = atoi(v->who);   // "pid.exe"
        double cap = vsync_cap_for(pid);
        auto capNext = clk::now() + std::chrono::milliseconds(250);
        auto rate = [&] { double p = vsync_hz(); return cap > 0 && cap < p ? cap : p; };
        double hz = rate();
        uint64_t div = 1;
        auto period = std::chrono::nanoseconds((int64_t)(1e9 / hz));
        const bool ext = hostVsyncOn(), stamp = vsyncStampOn();
        if (ext) registerTicks(v);
        // Timer ticks on one process-wide grid (stamp mode), so every client sees the same tick times.
        static const clk::time_point epoch = clk::now();
        auto first_tick = [&] {
            auto now = clk::now();
            if (!stamp) return now + period;
            return epoch + ((now - epoch) / period + 1) * period;   // next grid point: at most one period away
        };
        auto next = first_tick();
        std::unique_lock<std::mutex> lk(v->mu);
        uint64_t seen = v->tickSeq;
        while (!v->stop) {
            if (clk::now() >= capNext) {
                lk.unlock();
                cap = vsync_cap_for(pid);   // takes the kernel lock: never under v->mu
                lk.lock();
                capNext = clk::now() + std::chrono::milliseconds(250);
            }
            if (double h = rate(); h != hz) {   // rate changed (experimental 120 Hz): new period from now
                hz = h;
                div = std::max<uint64_t>(1, (uint64_t)(vsync_hz() / hz + 0.5));
                if (cap > 0) fprintf(stderr, "[vsync] %s: %.0f Hz\n", v->who, hz);
                period = std::chrono::nanoseconds((int64_t)(1e9 / hz));
                next = clk::now() + period;
            }
            if (!(v->cb && v->notifyPortSet)) {
                v->cv.wait(lk);
                next = first_tick();
                seen = v->tickSeq;
                continue;
            }
            uint64_t due;
            if (ext && v->tickSeq != seen) {   // host tick: send now; watchdog 2.5 periods out
                seen = v->tickSeq;
                due = v->tickNs;
                next = clk::now() + period * 5 / 2;
                if (div > 1 && v->tickNo % div) continue;   // capped: not this one
            } else {
                if (v->cv.wait_until(lk, next) != std::cv_status::timeout) continue;  // state changed / tick: re-check
                due = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count();
                next += period;
                auto now = clk::now();
                if (ext && next <= now) next += ((now - next) / period + 1) * period;   // after a stall: skip, no burst
            }
            if (!(v->cb && v->notifyPortSet) || v->stop) continue;
            uint64_t cb = v->cb, rc = v->refcon;
            uint32_t nt = v->notifyType;
            uint64_t n = ++v->count;
            auto send = v->send;
            char who[64];
            memcpy(who, v->who, sizeof who);
            lk.unlock();
            if (perf::on) perf::vsync_sent_slow(due);
            auto [ts, tps] = g->now();
            // Lateness on the steady clock (the clock of `due`), taken off the guest clock reading: only the
            // few ms of lateness are converted, so the two clocks need not share an epoch or rate.
            uint64_t sent = kern::timerq::steady_ns(), late = sent > due ? sent - due : 0;
            if (stamp && late < 1000000000ull) {
                uint64_t lt = (uint64_t)((double)late * (double)tps / 1e9);
                ts = ts > lt ? ts - lt : 0;
            }
            if (perf::on) perf::vsync_stamp(v.get(), who, (uint64_t)((double)ts * 1e9 / (double)tps), late);
            uint8_t body[124];
            size_t bn = buildVsync(body, cb, rc, n, ts, (uint64_t)(tps / hz));
            if (send) send(nt, 53 /* kOSNotificationMessageID */, body, bn);
            lk.lock();
        }
    }

#endif

    int externalMethod(uint32_t sel, const uint64_t* sIn, uint32_t nIn, const void* stIn, size_t stInSize,
                       uint64_t* sOut, uint32_t* nOut, void* stOut, size_t* stOutSize) override {
        if (g->cfg.trace) fprintf(stderr, "[gfx] AppleCLCD sel %u nIn=%u st=%zu outcap=%u stcap=%zu\n", sel, nIn, stInSize,
                                  nOut ? *nOut : 0, stOutSize ? *stOutSize : (size_t)0);
        uint32_t outCap = nOut ? *nOut : 0;
        if (nOut) *nOut = 0;
        size_t stCap = stOutSize ? *stOutSize : 0;
        if (stOutSize) *stOutSize = 0;
        auto ret = [&](std::initializer_list<uint64_t> v) {
            uint32_t i = 0;
            for (uint64_t x : v) { if (i < outCap && sOut) sOut[i] = x; i++; }
            if (nOut) *nOut = i < outCap ? i : outCap;
            return kIOReturnSuccess;
        };
        switch (sel) {
            case 3: {  // GetLayerDefaultSurface -> IOSurface id 1
                return ret({1});
            }
            case 4:  // SwapBegin
                return ret({++swapId});
            case 5:  // SwapEnd(swap block)
                // iPhone OS 1.x sends 128 bytes: the iOS 4 layout (ids +4, src +0x10, dst +0x40, mask +0x70,
                // bg +0x78) without its last 12. Later releases send 140 or more.
                if (!stIn || (stInSize < 140 && stInSize != 128)) return kIOReturnBadArgument;
                if (g->cfg.trace && stInSize > 140) {
                    std::string h;
                    char b[16];
                    for (uint32_t i = 0; i + 4 <= stInSize; i += 4) { snprintf(b, sizeof b, "%s%08x", i ? " " : "", *(const uint32_t*)((const uint8_t*)stIn + i)); h += b; }
                    fprintf(stderr, "[gfx] swap block (%u): %s\n", (unsigned)stInSize, h.c_str());
                }
                g->composeAndPresent((const uint8_t*)stIn, stInSize);
                return kIOReturnSuccess;
            case 6:   // SwapWait: SwapEnd presents synchronously, so every swap is already done
            case 20:  // SwapSignal (EAGL's per-swap signal)
                return kIOReturnSuccess;
            case 7:  // GetID
                return ret({0xc846e000u});
            case 8:  // GetDisplaySize
                return ret({g->cfg.width, g->cfg.height});
            case 9:   // Enable/DisableVSyncNotifications(cb, refcon) [iOS <= 12]
            case 72: { // Enable/DisableNotification(cb, refcon, type, 0) [iOS 13: type 5 = VSync]
                if (nIn < 2) return kIOReturnBadArgument;
                if (sel == 72 && (nIn < 3 || sIn[2] != 5)) return kIOReturnSuccess;
                std::lock_guard<std::mutex> lk(vs->mu);
                vs->cb = sIn[0];
                vs->refcon = sIn[1];
#ifdef __APPLE__
                {   // host thread name pid.exe.tid -> pid.exe (perf [vsync] lines, arm log below)
                    pthread_getname_np(pthread_self(), vs->who, sizeof vs->who);
                    if (char* dot = strrchr(vs->who, '.')) *dot = 0;
                }
#endif
                if (vs->cb && !vs->running) fprintf(stderr, "[vsync] client armed: %s\n", vs->who);
                if (host && host->send_async) vs->send = host->send_async;
                if (vs->cb && !vs->running) {
                    vs->running = true;
#ifdef IOS_USER_COOPERATIVE
                    startVsyncTimer(vs, g);
#else
                    kern::timerq::service("vsync", [vs = vs, g = g] { vsyncLoop(vs, g); }).detach();
#endif
                }
                vs->cv.notify_all();
                return kIOReturnSuccess;
            }
            case 15:  // SetDebugFlags(mask, flags) -> flags
                if (nIn >= 2) debugFlags = (debugFlags & ~(uint32_t)sIn[0]) | ((uint32_t)sIn[1] & (uint32_t)sIn[0]);
                return ret({debugFlags});
            case 17:  // SetGammaTable
                if (stIn && stInSize >= sizeof gamma) memcpy(gamma, stIn, sizeof gamma);
                return kIOReturnSuccess;
            case 27:  // GetGammaTable
                if (!stOut || stCap < sizeof gamma) return kIOReturnBadArgument;
                memcpy(stOut, gamma, sizeof gamma);
                *stOutSize = sizeof gamma;
                return kIOReturnSuccess;
            case 2:   // WaitSurface(surface id, timeout) after a new IOSurface (inferred from the call shape:
                      // 2 scalars in, nothing out). SwapEnd presents synchronously, so no surface is
                      // ever still on screen: done.
                return kIOReturnSuccess;
            case 18:  // IsMainDisplay
                return ret({1});
            case 25:  // GetDigitalOutState
                return ret({0});
            case 28:  // GetDotPitch: the panel's ppi (MobileGestalt main-screen-pitch). 326 unless the device sets it
                      // (iPad mini 163: UIKit then uses its 163r keyboard sizes; at 326 the keys' labels drew 2x).
                return ret({profile::dev().dot_pitch ? (uint64_t)profile::dev().dot_pitch : 326u});
            case 49:  // IOMobileFramebufferSurfaceIsReplaceable(id) -> bool (SwapEnd presents synchronously, so always replaceable)
                return ret({1});
            case 50: case 55: case 57: case 68: case 74:  // iOS 13 IOMobileFramebuffer display/color/swap options: accepted
                for (uint32_t i = 0; i < outCap && sOut; i++) sOut[i] = 0;
                if (nOut) *nOut = outCap;
                if (stOut && stCap) { memset(stOut, 0, stCap); *stOutSize = stCap; }
                return kIOReturnSuccess;
            case 78:  // SetBlock (iOS 13 calibration/color block): accepted
                return kIOReturnSuccess;
            case 79:  // GetBlock (iOS 13 calibration/color block): zeroed block
                if (stOut && stCap) { memset(stOut, 0, stCap); *stOutSize = stCap; }
                return kIOReturnSuccess;
            case 10: case 11: case 12: case 13: case 14: case 16: case 19: case 21: case 22: case 23:
            case 26: case 30: case 31: case 32: case 33: case 34: case 35:
                // power, TV out, flags, white-on-black, hot plug, display device, dithering, CRC ...: accepted
                for (uint32_t i = 0; i < outCap && sOut; i++) sOut[i] = 0;
                if (nOut) *nOut = outCap;
                return kIOReturnSuccess;
            default:  // 0-2 (old surface API), 24 HDCP, 29 display area: unknown output layouts
                fprintf(stderr, "[gfx] AppleCLCD UNIMPLEMENTED selector %u\n", sel);
                return kIOReturnUnsupported;
        }
    }
};

}  // namespace

std::unique_ptr<UserClient> makeClcdClient(std::shared_ptr<Gfx> g) {
    return std::make_unique<ClcdClient>(std::move(g));
}

static std::atomic<double> g_vsyncHz{60.0};
static std::mutex g_capMu;
static std::function<double(int)> g_capFn;
void set_vsync_cap(std::function<double(int pid)> fn) { std::lock_guard<std::mutex> l(g_capMu); g_capFn = std::move(fn); }
double vsync_cap_for(int pid) { std::lock_guard<std::mutex> l(g_capMu); return g_capFn && pid > 0 ? g_capFn(pid) : 0; }
void set_vsync_hz(double hz) { g_vsyncHz.store(hz, std::memory_order_relaxed); }
double vsync_hz() { return g_vsyncHz.load(std::memory_order_relaxed); }
static std::atomic<uint64_t> g_pacedNs{0};
void note_paced_present() { g_pacedNs.store(kern::timerq::steady_ns(), std::memory_order_relaxed); }

}  // namespace gfx

#ifndef IOS_USER_COOPERATIVE
// Host display-link tick (iOS app, main thread). ts_ns = the vsync time on the steady clock. A no-op unless
// a vsync loop has registered (PURPLISH_HOSTVSYNC unset or 1).
extern "C" void purplish_host_vsync(uint64_t ts_ns) { gfx::ClcdClient::hostTick(ts_ns); }
// Host display link (host/display_ios.mm): the rate to run at now.
extern "C" double purplish_vsync_hz() { return gfx::vsync_hz(); }
#endif

// Experimental frame generation (host/upscale.mm): ns since a paced game (main.cpp gles_pace) last presented,
// on the steady clock; UINT64_MAX if none ever did.
extern "C" uint64_t purplish_paced_present_age_ns() {
    uint64_t t = gfx::g_pacedNs.load(std::memory_order_relaxed);
    return t ? kern::timerq::steady_ns() - t : UINT64_MAX;
}
