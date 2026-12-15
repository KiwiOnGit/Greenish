// kqueue / kevent. A guest kqueue is a host kqueue (fd filters, signals, timers pass through,
// with 32-bit <-> 64-bit struct kevent translation) plus a list of EVFILT_MACHPORT knotes that
// are checked against the IPC state. A host EVFILT_USER event wakes a blocked kevent() whenever
// a message is queued anywhere (Ipc::on_enqueue) or the task exits. Host events are fetched no
// more than the guest's list can take (see sys_kevent): a fetched-and-dropped EV_DISPATCH or
// EV_CLEAR event is lost for good.
#include "profile/profile.h"
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "kern/abi64.h"
#include "kern/kernel.h"
#include "kern/hostio.h"

namespace kern {
namespace {

constexpr uintptr_t kWakeIdent = 0x10c0de;
constexpr int16_t kFiltMachPort = -8;

#pragma pack(push, 4)
struct GKevent32 {  // armv7 struct kevent
    uint32_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int32_t data;
    uint32_t udata;
};
#pragma pack(pop)
static_assert(sizeof(GKevent32) == 20);
// One guest event, either layout. ext0/ext1 are kevent64_s ext[2] (0 for 32-bit kevent).
// ident/data/udata are 64-bit so kevent64 keeps them whole; the 32-bit kevent layout narrows on copy.
struct GKevent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext0 = 0, ext1 = 0;
    uint32_t qos = 0, xflags = 0;
    uint64_t ext2 = 0, ext3 = 0;
};

// MACH_RCV_MSG in a kevent64 EVFILT_MACHPORT knote's fflags (iOS 6 libdispatch): like xnu-2050
// filt_machport, the kernel receives the message itself into ext[0] (buffer) / ext[1] (size) and
// returns the mach_msg result in fflags. 32-bit kevent never carries it.
constexpr uint32_t kMachRcvMsg = 0x2, kMachRcvLarge = 0x4, kMachRcvTimeout = 0x100;
constexpr uint32_t kMachRcvOptMask = kMachRcvMsg | kMachRcvLarge | 0xff000000u;   // + trailer type/elements

struct MachKnote {
    uint32_t name; uint16_t flags; uint32_t fflags; uint64_t udata; bool enabled = true;
    uint64_t ext0 = 0, ext1 = 0; bool direct = false;
    std::weak_ptr<ipc::Port> bound_port;
    std::weak_ptr<ipc::PortSet> bound_pset;
    bool bound = false, is_pset = false;
};
inline bool mach_knote_matches(const MachKnote& kn, const ipc::Entry* e) {
    if (!e) return false;
    if (!kn.bound) return true;
    if (kn.is_pset) {
        auto ps = kn.bound_pset.lock();
        return ps && (e->type & ipc::TYPE_PORT_SET) && e->pset.get() == ps.get();
    }
    auto p = kn.bound_port.lock();
    return p && (e->type & ipc::TYPE_RECEIVE) && e->port.get() == p.get();
}
// EVFILT_SIGNAL / EVFILT_PROC: guest signals and pids are not host ones, so these are kept here
// and fired by the kernel's signal and exit paths. EVFILT_VM (libdispatch DISPATCH_SOURCE_TYPE_VM, UIKit's
// memory warning) too: guest memory pressure is the host app's, fired by kq_post_vm_pressure.
constexpr int16_t kEVFILT_VM = -12;
constexpr uint32_t kNOTE_VM_PRESSURE = 0x80000000u;
struct SoftKnote {
    int16_t filter; uint64_t ident; uint16_t flags; uint32_t fflags; uint64_t udata; bool enabled = true;
    uint32_t pend_fflags = 0; int64_t data = 0; bool pending = false;
};
// A guest kqueue is two host kqueues: G (the guest-visible fd: guest fd filters, timers, plus a
// "ready" EVFILT_USER fired only when a Mach or soft knote has an event, so select()/poll() on
// the kqueue fd reports readable exactly when kevent() would return something) and W, private,
// on which a blocked kevent() waits: G readable or a wakeup (exit, signal kick).
// Host fd knotes (EVFILT_READ/WRITE/VNODE) are keyed by host fd, but XNU keys them by the guest fd
// and drops them when that fd is closed in the owning process. FdReg records which guest fd each
// host knote was registered through: it is the ident returned to the guest (a dup of the same host
// file must not answer for it), and closing that guest fd deletes the host knote (kq_fd_closed).
// Without this a pipe read end that a forked child still held kept firing EV_EOF into launchd with
// the udata of a job it had already freed (use after free: "pointer being freed/reallocated was
// not allocated" aborts in launchd).
// It also keeps the knote's last registration (flags, fflags, data, udata, enabled), so the knote can be
// put back when the host file under hfd is swapped (kq_host_fd_replaced).
struct FdReg {
    int gfd; int16_t filter; int hfd;
    uint16_t flags = 0; uint32_t fflags = 0; int64_t data = 0; uint64_t udata = 0; bool enabled = true;
};
// Filters whose ident is a file descriptor (translated guest <-> host). EVFILT_SOCK (-13): socket state
// (connected, reset, closed...); iOS 8 CFNetwork arms it on every TCP socket and drops the connection if it fails.
inline bool fd_filter(int16_t f) { return f == EVFILT_READ || f == EVFILT_WRITE || f == EVFILT_VNODE || (f == -13 && profile::ios8plus()); }
struct Kq {
    Task* owner = nullptr; FdTable* fdt = nullptr; int w = -1;
    uint64_t kq_id = 0;
    bool pump = false;
    bool in_flight = false;
    std::vector<MachKnote> mach; std::vector<SoftKnote> soft; std::vector<FdReg> regs;
    struct WlSyncWaiter { uint64_t ident; bool discover = false; bool woken = false; };
    std::deque<WlSyncWaiter*> wl_waiters;   // waiters blocked in NOTE_WL_SYNC_WAIT
    std::vector<uint64_t> wl_early_wakes;   // exact idents from NOTE_WL_SYNC_WAKE before waiter entered
    bool wl_servicer_early_wake = false;    // for !discover waiter when servicer finished first
    std::chrono::steady_clock::time_point wl_handoff_until{};  // pause pump while woken sync waiter acquires dq_state
    std::shared_ptr<std::condition_variable> pump_cv = std::make_shared<std::condition_variable>();
};
constexpr uintptr_t kReadyIdent = 0x10c0df;

std::mutex g_mu;
std::condition_variable g_wl_cv;
std::map<int, Kq> g_kqs;  // host kqueue fd -> state
int g_master_kq = -1;
bool g_master_started = false;
std::set<int> g_master_pending;   // workloop kqfds to re-check in master pump

void trigger(int fd, uintptr_t ident) {
    struct kevent ev;
    EV_SET(&ev, ident, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr);
}
void wake_master_locked(int kqfd = -1) {
    if (kqfd >= 0) g_master_pending.insert(kqfd);
    if (g_master_kq >= 0) trigger(g_master_kq, kWakeIdent);
}
void wake_one(int fd) { trigger(fd, kReadyIdent); }   // soft knote fired: G becomes readable -> w -> g_master_kq
// Untrigger G's ready event (delete + re-add drops a pending activation; g_mu held). kevent() calls
// it before re-checking what is left when it filled the guest list from Mach or soft knotes and
// never fetched from G, or the trigger would outlive the event: select() would then report
// the kqueue readable with nothing to return (fairplayd blocked in kevent() forever on a NOTE_EXIT
// it had already taken, which hung checkpointd and, behind it, Settings > Wallpaper).
void reset_ready(int fd) {
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_DELETE, 0, 0, nullptr);
    EV_SET(&ev[1], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 2, nullptr, 0, nullptr);
}

// Is any enabled Mach knote of this kq ready? (Ipc::mu and g_mu held)
bool mach_any(Kq& kq) {
    if (!kq.owner || kq.owner->zombie) return false;
    for (auto& kn : kq.mach) {
        if (!kn.enabled) continue;
        ipc::Entry* e = kq.owner->space.find(kn.name);
        if (!mach_knote_matches(kn, e)) continue;
        if ((e->type & ipc::TYPE_RECEIVE) && e->port && !e->port->queue.empty()) return true;
        if (e->type & ipc::TYPE_PORT_SET)
            for (ipc::Port* p : e->pset->members)
                if (!p->queue.empty()) return true;
    }
    return false;
}

// Ipc::on_enqueue (Ipc::mu held): a message was queued somewhere, or a task is exiting.
// A direct receive in mach_ready runs with g_mu held and can queue notifications (copyout
// releases rights): then the scan is deferred until mach_ready returns (t_defer).
// With a port: a Mach knote names a right in its kqueue owner's space, and a port (or a set holding it) can
// only be watched from the space with its receive right, so only the receiver's kqueues can have become
// ready (xnu keeps the knotes on the port's klist for the same reason). Others are not scanned.
thread_local bool t_in_ready = false, t_deferred = false;
void on_enqueue_locked(ipc::Port* port = nullptr) {
    static const bool all = getenv("IOSUSER_KQ_SCAN_ALL") != nullptr;   // debug: the old scan of every kqueue
    Task* only = port && !all ? port->receiver : nullptr;
    if (port && !all && !only) return;   // in transit or a kernel object: in no space, no knote can see it
    for (auto& [fd, kq] : g_kqs) {
        if (only && kq.owner != only) continue;
        if (mach_any(kq)) { trigger(fd, kReadyIdent); if (kq.pump) wake_master_locked(fd); }
        if (kq.owner && kq.owner->exiting) trigger(kq.w, kWakeIdent);
    }
}
void on_enqueue(ipc::Port* port) {
    if (t_in_ready) { t_deferred = true; return; }   // the deferred pass scans every kqueue
    std::lock_guard<std::mutex> g(g_mu);
    on_enqueue_locked(port);
}

void wake_all() {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) trigger(kq.w, kWakeIdent);
}

Ret sys_kqueue(Kernel& k, const uint32_t*) {
    int fd = hostio::kqueue();
    if (fd < 0) return Ret::fail(errno);
    int w = hostio::kqueue();
    struct kevent ev[2];
    EV_SET(&ev[0], kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, ev, 1, nullptr, 0, nullptr);
    EV_SET(&ev[0], (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
    EV_SET(&ev[1], kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(w, ev, 2, nullptr, 0, nullptr);
    {
        std::lock_guard<std::mutex> g(g_mu);
        Kq q;
        q.owner = &k.task();
        q.fdt = &k.task().fds;
        q.w = w;
        g_kqs[fd] = q;
    }
    // Once per Kernel (the host app runs a new one when it switches devices).
    static std::atomic<void*> armed{nullptr};
    if (armed.load() != &k.ipc) {
        std::lock_guard<std::mutex> g(g_mu);
        if (armed.load() != &k.ipc) { k.ipc.on_enqueue = on_enqueue; armed = &k.ipc; }
    }
    return Ret::ok(k.new_fd(fd, false, true));
}

// Pending soft events (g_mu held).
void soft_ready(Kq& kq, std::vector<GKevent>& out, size_t max) {
    for (auto& kn : kq.soft) {
        if (!kn.enabled || !kn.pending || out.size() >= max) continue;
        uint16_t fl = kn.flags;
        if (kn.filter == EVFILT_PROC && (kn.pend_fflags & NOTE_EXIT)) fl |= EV_EOF;
        out.push_back(GKevent{kn.ident, kn.filter, fl, kn.pend_fflags, kn.data, kn.udata});
        kn.pending = false;
        kn.pend_fflags = 0;
        kn.data = 0;
        if (kn.flags & (EV_ONESHOT | EV_DISPATCH)) kn.enabled = false;
    }
    kq.soft.erase(std::remove_if(kq.soft.begin(), kq.soft.end(), [](const SoftKnote& n) { return (n.flags & EV_ONESHOT) && !n.enabled; }), kq.soft.end());
}

// Pending EVFILT_MACHPORT events (Ipc::mu held, via lk).
void mach_ready(Kernel& k, Kq& kq, std::vector<GKevent>& out, size_t max, std::unique_lock<std::mutex>& lk) {
    Task& t = *kq.owner;
    for (auto& kn : kq.mach) {
        if (!kn.enabled || out.size() >= max) continue;
        ipc::Entry* e = t.space.find(kn.name);
        if (!mach_knote_matches(kn, e)) { if (kn.bound) kn.enabled = false; continue; }
        ipc::Port* ready = nullptr;
        if (e->type & ipc::TYPE_RECEIVE) { if (!e->port->queue.empty()) ready = e->port.get(); }
        else if (e->type & ipc::TYPE_PORT_SET)
            for (ipc::Port* p : e->pset->members)
                if (!p->queue.empty()) { ready = p; break; }
        if (!ready) continue;
        // Like xnu-1504 filt_machport: data = the name of the port holding the message (a member
        // for a port set). libdispatch looks its source up by this name; with anything else it
        // never disables the knote and its manager thread spins on the same event.
        auto rn = t.space.rev.find(ready);
        uint32_t rname = rn != t.space.rev.end() ? rn->second : kn.name;
        GKevent ev{kn.name, kFiltMachPort, kn.flags, kn.fflags, (int64_t)(uint32_t)rname, kn.udata, kn.ext0, kn.ext1};
        if (kn.direct && &t == &k.task()) {
            // Direct receive (xnu-2050 filt_machport). Never waits; on MACH_RCV_TOO_LARGE with
            // MACH_RCV_LARGE the message stays queued and data/ext[1] give its port and size.
            uint32_t opt = (kn.fflags & kMachRcvOptMask) | kMachRcvTimeout;
            int32_t kr = k.ipc.receive(t, (uint32_t)kn.ext0, opt, (uint32_t)kn.ext1, rname, 0, lk);
            if (kr == ipc::RCV_TIMED_OUT) continue;
            ev.fflags = (uint32_t)kr;
            ev.data = 0;
            if (kr == ipc::KERN_SUCCESS) ev.ext1 = t.mem->r32((uint32_t)kn.ext0 + 4);
            else if (kr == ipc::RCV_TOO_LARGE && (kn.fflags & kMachRcvLarge)) { ev.data = (int64_t)(uint32_t)rname; ev.ext1 = t.mem->r32((uint32_t)kn.ext0 + 4); }
            if (k.trace) {
                uint32_t h[6] = {}, b = (uint32_t)kn.ext0;
                t.mem->read(b, h, 24);
                uint32_t tb = b + ((h[1] + 3) & ~3u), tr[15] = {};
                if (kr == ipc::KERN_SUCCESS) t.mem->read(tb, tr, 60);
                fprintf(stderr, "[kq] t%llu machport 0x%x direct receive -> 0x%x size %llu (bits 0x%x remote 0x%x local 0x%x id 0x%x; trailer type %u size %u seq %u ctx 0x%x%08x)\n",
                        (unsigned long long)k.thread().tid, rname, (uint32_t)kr, (unsigned long long)ev.ext1, h[0], h[2], h[3], h[5], tr[0], tr[1], tr[2], tr[14], tr[13]);
                if (kr == ipc::KERN_SUCCESS && h[1] > 24) {
                    uint32_t w[16] = {}, n = std::min<uint32_t>((h[1] - 24) / 4, 16);
                    t.mem->read(b + 24, w, n * 4);
                    fprintf(stderr, "[kq]   body:");
                    for (uint32_t i = 0; i < n; i++) fprintf(stderr, " %08x", w[i]);
                    fprintf(stderr, "\n");
                }
            }
        } else if (kn.fflags & kMachRcvMsg) {
            ev.fflags = (uint32_t)ipc::RCV_TOO_LARGE;
            ev.data = (int64_t)(uint32_t)rname;
            ev.ext0 = 0;
            ev.ext1 = ready->queue.front()->data.size() + 64;
        }
        out.push_back(ev);
        if (kn.flags & EV_ONESHOT) kn.enabled = false;
        if (kn.flags & EV_DISPATCH) kn.enabled = false;
    }
}

// kevent(kq, changelist, nchanges, eventlist, nevents, const struct timespec* timeout)
// kevent64_s (iOS 6): ident u64, filter i16, flags u16, fflags u32, data i64, udata u64, ext[2] u64.
// A 64-bit task's struct kevent (LP64) is kevent64_s without ext[2]: 32 bytes.
bool kev_read(Kernel& k, bool k64, uint32_t addr, uint32_t i, GKevent& c) {
    if (!k64 && k.mem().is64) {
        uint8_t b[32];
        if (!k.mem().read(addr + 32 * i, b, 32)) return false;
        c = GKevent{};
        memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
        memcpy(&c.fflags, b + 12, 4); memcpy(&c.data, b + 16, 8); memcpy(&c.udata, b + 24, 8);
        return true;
    }
    if (!k64) {
        GKevent32 g;
        if (!k.mem().read(addr + 20 * i, &g, sizeof g)) return false;
        c = GKevent{g.ident, g.filter, g.flags, g.fflags, g.data, g.udata};   // data sign-extends (intptr_t)
        return true;
    }
    uint8_t b[48];
    if (!k.mem().read(addr + 48 * i, b, 48)) return false;
    memcpy(&c.ident, b, 8); memcpy(&c.filter, b + 8, 2); memcpy(&c.flags, b + 10, 2);
    memcpy(&c.fflags, b + 12, 4); memcpy(&c.data, b + 16, 8); memcpy(&c.udata, b + 24, 8);
    memcpy(&c.ext0, b + 32, 8); memcpy(&c.ext1, b + 40, 8);
    return true;
}
void kev_write(Kernel& k, bool k64, uint32_t addr, uint32_t i, const GKevent& e) {
    if (!k64 && k.mem().is64) {
        uint8_t b[32];
        memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
        memcpy(b + 12, &e.fflags, 4); memcpy(b + 16, &e.data, 8); memcpy(b + 24, &e.udata, 8);
        k.mem().write(addr + 32 * i, b, 32);
        return;
    }
    if (!k64) {
        GKevent32 g{(uint32_t)e.ident, e.filter, e.flags, e.fflags, (int32_t)e.data, (uint32_t)e.udata};
        k.mem().write(addr + 20 * i, &g, 20);
        return;
    }
    uint8_t b[48] = {};
    memcpy(b, &e.ident, 8); memcpy(b + 8, &e.filter, 2); memcpy(b + 10, &e.flags, 2);
    memcpy(b + 12, &e.fflags, 4);
    memcpy(b + 16, &e.data, 8);
    memcpy(b + 24, &e.udata, 8);
    memcpy(b + 32, &e.ext0, 8); memcpy(b + 40, &e.ext1, 8);
    k.mem().write(addr + 48 * i, b, 48);
}

Ret sys_kevent_impl(Kernel& k, uint32_t* a, bool k64) {
    // a[5] (kevent64 `flags`) is ignored, as in xnu 2107 (kevent_internal: __unused flags; the iOS 6 SDK has
    // no KEVENT_FLAG_*). The timeout is checked first (itimerfix: negative or >= 1e9 ns is EINVAL).
    uint32_t tsaddr = k64 ? a[6] : a[5];
    int32_t tsv[2] = {0, 0};
    if (tsaddr) {
        if (!abi64::read_tvs(k.mem(), tsaddr, tsv, 1)) return Ret::fail(EFAULT);
        if (tsv[0] < 0 || tsv[1] < 0 || tsv[1] >= 1000000000) return Ret::fail(EINVAL);
    }
    FileRef kqf = k.task().fds.get((int)a[0]);
    if (!kqf || !kqf->kqueue) return Ret::fail(EBADF);
    int kqfd = kqf->fd;
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_kqs.count(kqfd)) return Ret::fail(EBADF);
    }
    std::vector<GKevent> out;
    const uint32_t max = a[4];
    // xnu kevent_internal: an error or EV_RECEIPT takes an output slot (data = errno). With no slot left
    // an error ends the call and is returned as the errno (nevents == 0: the first error).
    int32_t fatal = 0;
    auto emit = [&](const GKevent& ev, int32_t err) {
        if (out.size() < max) { out.push_back(ev); return true; }
        if (err) fatal = err;
        return err == 0;
    };
    // Changes.
    for (uint32_t i = 0; i < a[2] && !fatal; i++) {
        GKevent c;
        if (!kev_read(k, k64, a[1], i, c)) return Ret::fail(EFAULT);
        if (k.trace) fprintf(stderr, "[kq] t%llu change ident %llu filter %d flags 0x%x fflags 0x%x udata 0x%llx\n", (unsigned long long)k.thread().tid, (unsigned long long)c.ident, c.filter, c.flags, c.fflags, (unsigned long long)c.udata);
        if (c.filter == kFiltMachPort) {
            int32_t err = 0;
            std::shared_ptr<ipc::Port> bp;
            std::shared_ptr<ipc::PortSet> bps;
            if (!(c.flags & EV_DELETE)) {
                std::lock_guard<std::mutex> lk(k.ipc.mu);
                ipc::Entry* e = k.task().space.find((uint32_t)c.ident);
                if (e) {
                    if (e->type & ipc::TYPE_PORT_SET) bps = e->pset;
                    else if (e->type & ipc::TYPE_RECEIVE) bp = e->port;
                }
            }
            {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].mach;
                auto it = std::find_if(v.begin(), v.end(), [&](const MachKnote& n) { return n.name == c.ident; });
                if (c.flags & EV_DELETE) { if (it != v.end()) v.erase(it); else err = ENOENT; }
                else {
                    if (it == v.end()) {
                        if (!(c.flags & EV_ADD)) err = ENOENT;
                        else { v.push_back(MachKnote{(uint32_t)c.ident, c.flags, c.fflags, c.udata, true}); it = v.end() - 1; }
                    }
                    if (!err) {
                        it->udata = c.udata;
                        it->direct = k64 && (c.fflags & kMachRcvMsg);   // only kevent64 (iOS 6) asks for it
                        if (k64) { it->fflags = c.fflags; it->ext0 = c.ext0; it->ext1 = c.ext1; }
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                        if (bp || bps) {
                            it->bound_port = bp; it->bound_pset = bps;
                            it->is_pset = (bps != nullptr); it->bound = true;
                        }
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    }
                }
            }
            if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
            continue;
        }
        if (c.filter == EVFILT_PROC || c.filter == EVFILT_SIGNAL || c.filter == kEVFILT_VM) {
            int32_t err = 0;
            if (c.filter == EVFILT_PROC && (c.flags & EV_ADD)) {
                std::lock_guard<std::mutex> g(k.ipc.mu);
                Task* t = k.find_task((int)(uint32_t)c.ident);
                if (!t || t->zombie) err = ESRCH;
            }
            if (!err) {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].soft;
                auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) { return n.filter == c.filter && n.ident == c.ident; });
                if ((c.flags & EV_DELETE) && !(c.filter == -17 && (c.flags & EV_ADD))) { if (it != v.end()) v.erase(it); else if (c.filter != -17) err = ENOENT; }
                else {
                    if (it == v.end() && (c.flags & EV_ADD)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                    if (it != v.end()) {
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                        if (c.filter == kEVFILT_VM) it->flags |= EV_CLEAR;   // xnu filt_vmattach
                        it->fflags = c.fflags;
                        it->udata = c.udata;
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    } else if (c.filter != -17) err = ENOENT;
                }
            }
            if (k.trace) fprintf(stderr, "[kq] %d soft knote %s %llu flags 0x%x fflags 0x%x -> %d\n", k.task().pid, c.filter == EVFILT_PROC ? "proc" : c.filter == kEVFILT_VM ? "vm" : "signal", (unsigned long long)c.ident, c.flags, c.fflags, err);
            if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
            continue;
        }
        uintptr_t ident = c.ident;
        if (fd_filter(c.filter)) {
            int h = (c.ident >> 32) ? -1 : k.hfd((uint32_t)c.ident);
            if (h < 0) {
                int32_t e = (c.flags & EV_DELETE) ? ENOENT : EBADF;
                if (!emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, e, c.udata}, e)) break;
                continue;
            }
            ident = (uintptr_t)h;
        }
        struct kevent hc;
        EV_SET(&hc, ident, c.filter, c.flags | EV_RECEIPT, c.fflags, c.data, (void*)(uintptr_t)c.udata);   // 64-bit data/udata pass whole (host struct kevent)
        struct kevent res;
        struct timespec zero = {0, 0};
        int n = hostio::kevent(kqfd, &hc, 1, &res, 1, &zero);
        int32_t err = (n == 1 && (res.flags & EV_ERROR)) ? (int32_t)res.data : (n < 0 ? errno : 0);
        if (err && k.trace) fprintf(stderr, "[kq] change ident %llu filter %d -> error %d\n", (unsigned long long)c.ident, c.filter, err);
        if (fd_filter(c.filter)) {
            std::lock_guard<std::mutex> g(g_mu);
            auto& regs = g_kqs[kqfd].regs;
            auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.gfd == (int)(uint32_t)c.ident && r.filter == c.filter; });
            if (c.flags & EV_DELETE) { if (it != regs.end()) regs.erase(it); }
            else if (!err) {
                if (it == regs.end() && (c.flags & EV_ADD)) { regs.push_back(FdReg{(int)(uint32_t)c.ident, c.filter, (int)ident}); it = regs.end() - 1; }
                if (it != regs.end()) {
                    it->hfd = (int)ident;
                    it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                    it->fflags = c.fflags;
                    it->data = c.data;
                    it->udata = c.udata;
                    if (c.flags & EV_DISABLE) it->enabled = false;
                    else if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = true;
                }
            }
        }
        if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
    }
    if (fatal) {
        for (size_t i = 0; i < out.size(); i++) kev_write(k, k64, a[3], (uint32_t)i, out[i]);
        return Ret::fail(fatal);
    }
    if (a[2]) {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        if (mach_any(g_kqs[kqfd])) trigger(kqfd, kReadyIdent);
    }
    if (k.trace) fprintf(stderr, "[kq] t%llu kevent(%d, nchanges %u, nevents %u) -> %zu receipts/errors\n", (unsigned long long)k.thread().tid, kqfd, a[2], max, out.size());
    if (max == 0 || !out.empty()) {
        for (size_t i = 0; i < out.size(); i++) kev_write(k, k64, a[3], (uint32_t)i, out[i]);
        return Ret::ok((int64_t)out.size());
    }
    bool has_timeout = tsaddr != 0;
    struct timespec deadline_ts{};
    struct timeval start;
    gettimeofday(&start, nullptr);
    int64_t limit_ns = 0;
    if (has_timeout) {
        limit_ns = (int64_t)tsv[0] * 1000000000 + tsv[1];
    }
    Task& t = k.task();
    if (k.trace) fprintf(stderr, "[kq] t%llu kevent(%d) waiting (%s)\n", (unsigned long long)k.thread().tid, kqfd, has_timeout ? "timeout" : "forever");
    // Last pass: did Mach/soft knotes give events, and did the host fetch take kReadyIdent?
    bool from_ipc = false, ate_ready = false;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            std::lock_guard<std::mutex> g(g_mu);
            t_in_ready = true;
            mach_ready(k, g_kqs[kqfd], out, max, lk);
            t_in_ready = false;
            if (t_deferred) { t_deferred = false; on_enqueue_locked(); }
            soft_ready(g_kqs[kqfd], out, max);
        }
        from_ipc = !out.empty();   // out is empty at the top of every pass
        // Guest-visible host events (never blocks), then wait on W if there is nothing yet.
        // Fetch exactly the room left: a host event fetched but not handed to the guest is lost for
        // good when its knote is EV_CLEAR or EV_DISPATCH (libdispatch read/write sources are
        // EV_DISPATCH and its manager waits with nevents = 1; a dropped read event left lockdownd
        // never reading a client request, and SpringBoard/DataMigrator blocked in select forever).
        // Only our kReadyIdent (or a stale knote) can take a slot without giving the guest an
        // event; then fetch once more for that slot. A level-triggered event the first fetch
        // already returned comes back: skip it. An EV_CLEAR one that fired again: merge it.
        struct timespec zero = {0, 0};
        struct Seen { uintptr_t ident; int16_t filter; size_t idx; };
        std::vector<Seen> seen;
        ate_ready = false;
        for (int pass = 0; pass < 2 && out.size() < max; pass++) {
        std::vector<struct kevent> hev(max - out.size());
        int n = hostio::kevent(kqfd, nullptr, 0, hev.data(), (int)hev.size(), &zero);
        if (n < 0 && errno != EINTR) return Ret::fail(errno);
        bool internal = false;
        for (int i = 0; i < n; i++) {
            if (hev[i].filter == EVFILT_USER && (hev[i].ident == kWakeIdent || hev[i].ident == kReadyIdent)) { internal = ate_ready = true; continue; }
            if (pass > 0) {
                auto sit = std::find_if(seen.begin(), seen.end(), [&](const Seen& s) { return s.ident == hev[i].ident && s.filter == hev[i].filter; });
                if (sit != seen.end()) {
                    if (hev[i].flags & EV_CLEAR) {
                        GKevent& o = out[sit->idx];
                        o.fflags |= hev[i].fflags;
                        o.data = hev[i].filter == EVFILT_TIMER ? o.data + (int64_t)hev[i].data : (int64_t)hev[i].data;
                        o.flags |= (uint16_t)(hev[i].flags & (EV_EOF | EV_ERROR));
                    }
                    continue;
                }
            }
            uint64_t ident = (uint32_t)hev[i].ident;
            if (fd_filter(hev[i].filter)) {
                int g = -1;
                {
                    std::lock_guard<std::mutex> gl(g_mu);
                    auto& regs = g_kqs[kqfd].regs;
                    auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                    if (it != regs.end()) {
                        g = it->gfd;
                        if (hev[i].flags & EV_ONESHOT) regs.erase(it);   // the host dropped it
                    }
                }
                if (g < 0) {
                    // No guest fd owns this host knote any more (missed close path): never hand the
                    // guest a stale udata. Delete it so a level-triggered EOF stops waking us.
                    fprintf(stderr, "[kq] pid %d: dropping stale host knote fd %d filter %d udata 0x%x\n", t.pid, (int)hev[i].ident, hev[i].filter, (uint32_t)(uintptr_t)hev[i].udata);
                    struct kevent d;
                    EV_SET(&d, hev[i].ident, hev[i].filter, EV_DELETE, 0, 0, nullptr);
                    hostio::kevent(kqfd, &d, 1, nullptr, 0, nullptr);
                    internal = true;
                    continue;
                }
                ident = (uint32_t)g;
            }
            GKevent e{ident, hev[i].filter, (uint16_t)(hev[i].flags & ~EV_RECEIPT), hev[i].fflags, (int64_t)hev[i].data, (uint64_t)(uintptr_t)hev[i].udata};
            seen.push_back({hev[i].ident, hev[i].filter, out.size()});
            out.push_back(e);
        }
        if (!internal || n < (int)hev.size()) break;   // drained, or every slot went to the guest
        }
        // kReadyIdent was consumed with nothing to show: a message may have been queued after
        // mach_ready ran (its trigger is now gone). Look again instead of blocking on W.
        if (out.empty() && ate_ready && !t.exiting && !k.thread().kicked) continue;
        struct timespec* tp = &zero;
        if (out.empty() && !t.exiting && !k.thread().kicked) {
            if (has_timeout) {
                struct timeval now;
                gettimeofday(&now, nullptr);
                int64_t el = ((int64_t)now.tv_sec - start.tv_sec) * 1000000000 + ((int64_t)now.tv_usec - start.tv_usec) * 1000;
                int64_t left = limit_ns - el;
                if (left < 0) left = 0;
                deadline_ts = {(time_t)(left / 1000000000), (long)(left % 1000000000)};
                tp = &deadline_ts;
            } else {
                tp = nullptr;
            }
            int w;
            {
                std::lock_guard<std::mutex> g(g_mu);
                w = g_kqs[kqfd].w;
            }
            struct kevent wev[4];
            hostio::kevent(w, nullptr, 0, wev, 4, tp);
        }
        if (!out.empty() || t.exiting) break;
        if (k.thread().kicked) return Ret::fail(EINTR);
        if (has_timeout && tp && tp->tv_sec == 0 && tp->tv_nsec == 0) break;
    }
    {
        // G readable exactly when Mach or soft events are left (max reached). When the last pass
        // filled the list from Mach/soft knotes without fetching kReadyIdent from G (the list was
        // full first), the trigger that announced them is stale: drop it, then set it again if
        // anything is still pending. Both locks are held, so a post (kq_post_proc/signal,
        // on_enqueue) is either seen here or triggers after.
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        Kq& q = g_kqs[kqfd];
        if (from_ipc && !ate_ready) reset_ready(kqfd);
        bool more = mach_any(q);
        for (auto& kn : q.soft) more |= kn.enabled && kn.pending;
        if (more) trigger(kqfd, kReadyIdent);
    }
    for (size_t i = 0; i < out.size(); i++) kev_write(k, k64, a[3], (uint32_t)i, out[i]);
    if (k.trace) {
        fprintf(stderr, "[kq] kevent(%d) -> %zu events", kqfd, out.size());
        for (auto& e : out) fprintf(stderr, " {ident 0x%llx filter %d flags 0x%x fflags 0x%x data %lld}", (unsigned long long)e.ident, e.filter, e.flags, e.fflags, (long long)e.data);
        fprintf(stderr, "\n");
    }
    return Ret::ok((int64_t)out.size());
}

Ret sys_kevent(Kernel& k, const uint32_t* a) { uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i]; return sys_kevent_impl(k, v, false); }
Ret sys_kevent64(Kernel& k, const uint32_t* a) { uint32_t v[8] = {}; for (int i = 0; i < 8; i++) v[i] = a[i]; return sys_kevent_impl(k, v, true); }

// --- iOS 13 kevent_qos (syscall 374) -----------------------------------------------------------
constexpr uint32_t kKevFlagImmediate = 0x01;
constexpr uint32_t kKevFlagErrorEvents = 0x02;
constexpr uint32_t kKevFlagStackEvents = 0x04;
constexpr uint32_t kKevFlagWorkq = 0x20;
constexpr uint16_t kEvUdataSpecific = 0x0100;

void pack_kev_qos(const GKevent& e, uint8_t b[72]) {
    memset(b, 0, 72);
    memcpy(b + 0, &e.ident, 8);
    memcpy(b + 8, &e.filter, 2);
    memcpy(b + 10, &e.flags, 2);
    memcpy(b + 12, &e.qos, 4);
    memcpy(b + 16, &e.udata, 8);
    memcpy(b + 24, &e.fflags, 4);
    memcpy(b + 28, &e.xflags, 4);
    memcpy(b + 32, &e.data, 8);
    memcpy(b + 40, &e.ext0, 8);
    memcpy(b + 48, &e.ext1, 8);
    memcpy(b + 56, &e.ext2, 8);
    memcpy(b + 64, &e.ext3, 8);
}

bool read_kev_qos(Kernel& k, uint32_t addr, uint32_t i, GKevent& c) {
    uint8_t b[72];
    if (!k.mem().read(addr + 72 * i, b, 72)) return false;
    c = GKevent{};
    memcpy(&c.ident, b + 0, 8);
    memcpy(&c.filter, b + 8, 2);
    memcpy(&c.flags, b + 10, 2);
    memcpy(&c.qos, b + 12, 4);
    memcpy(&c.udata, b + 16, 8);
    memcpy(&c.fflags, b + 24, 4);
    memcpy(&c.xflags, b + 28, 4);
    memcpy(&c.data, b + 32, 8);
    memcpy(&c.ext0, b + 40, 8);
    memcpy(&c.ext1, b + 48, 8);
    memcpy(&c.ext2, b + 56, 8);
    memcpy(&c.ext3, b + 64, 8);
    return true;
}

int create_host_kq(Kernel& k, Task& t) {
    int fd = hostio::kqueue();
    if (fd < 0) return -1;
    struct kevent ev;
    EV_SET(&ev, kReadyIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr);
    {
        std::lock_guard<std::mutex> g(g_mu);
        Kq q;
        q.owner = &t;
        q.fdt = &t.fds;
        q.w = -1;
        g_kqs[fd] = q;
    }
    static std::atomic<void*> armed{nullptr};
    if (armed.load() != &k.ipc) {
        std::lock_guard<std::mutex> g(g_mu);
        if (armed.load() != &k.ipc) { k.ipc.on_enqueue = on_enqueue; armed = &k.ipc; }
    }
    return fd;
}

int ensure_wq_kq(Kernel& k, Task& t) {
    if (t.wq_kqfd >= 0) return t.wq_kqfd;
    t.wq_kqfd = create_host_kq(k, t);
    return t.wq_kqfd;
}

int ensure_id_kq(Kernel& k, Task& t, uint64_t id) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    auto it = t.id_kqfd.find(id);
    if (it != t.id_kqfd.end()) return it->second;
    int fd = create_host_kq(k, t);
    if (fd >= 0) {
        t.id_kqfd[id] = fd;
        std::lock_guard<std::mutex> kg(g_mu);
        auto kit = g_kqs.find(fd);
        if (kit != g_kqs.end()) kit->second.kq_id = id;
    }
    return fd;
}

void run_master_wq_pump(Kernel& k) {
    std::vector<int> todo;
    struct kevent evs[64];
    struct kevent wev[4];
    struct kevent hev[16];
    struct timespec zero = {0, 0};
    for (;;) {
        bool has_pending = false;
        {
            std::lock_guard<std::mutex> g(g_mu);
            has_pending = !g_master_pending.empty();
        }
        struct timespec ts = has_pending ? timespec{0, 5'000'000} : timespec{1, 0};
        int nw = hostio::kevent(g_master_kq, nullptr, 0, evs, 64, &ts);
        todo.clear();
        {
            std::lock_guard<std::mutex> g(g_mu);
            for (int fd : g_master_pending) todo.push_back(fd);
            g_master_pending.clear();
            for (int i = 0; i < nw; i++) {
                if (evs[i].filter == EVFILT_READ) {
                    int fd = (int)(intptr_t)evs[i].udata;
                    if (std::find(todo.begin(), todo.end(), fd) == todo.end()) todo.push_back(fd);
                }
            }
        }
        for (int kqfd : todo) {
            Task* tp = nullptr;
            int w = -1;
            {
                std::lock_guard<std::mutex> g(g_mu);
                auto it = g_kqs.find(kqfd);
                if (it == g_kqs.end() || !it->second.owner) continue;
                tp = it->second.owner;
                if (tp->exiting || tp->zombie) continue;
                w = it->second.w;
            }
            if (w >= 0) hostio::kevent(w, nullptr, 0, wev, 4, &zero);
            Task& t = *tp;
            std::vector<GKevent> out;
            uint64_t kq_id = 0;
            {
                std::unique_lock<std::mutex> lk(k.ipc.mu);
                std::lock_guard<std::mutex> g(g_mu);
                auto it = g_kqs.find(kqfd);
                if (it == g_kqs.end() || t.exiting || t.zombie) continue;
                Kq& q = it->second;
                if (q.in_flight) continue;   // kq_servicer_done will wake_master_locked(kqfd)
                auto now = std::chrono::steady_clock::now();
                if (q.wl_handoff_until != std::chrono::steady_clock::time_point{} && now < q.wl_handoff_until) {
                    g_master_pending.insert(kqfd);
                    continue;
                }
                q.wl_handoff_until = {};
                uint64_t dq_state = 0;
                bool has_dq = false;
                if (q.kq_id && t.mem && t.mem->is64 && (q.kq_id >> 32) == 1) {
                    uint64_t vtable = 0;
                    if (!t.mem->read((uint32_t)q.kq_id, &vtable, 8) || (vtable >> 32) != 1) continue;
                    has_dq = t.mem->read((uint32_t)q.kq_id + 0x38, &dq_state, 8);
                }
                // A workloop kq_id MUST still be a DISPATCH_QUEUE_ROLE_BASE_WLH (0x2000000000).
                // If the workloop was freed and its address reused by a regular serial queue (ROLE_INNER = 0)
                // or another object, delivering to it triggers "BUG IN LIBDISPATCH: Invalid wlh state".
                if (has_dq && (dq_state & 0x6000000000ULL) != 0x2000000000ULL) {
                    for (auto& kn : q.soft) kn.pending = false;
                    continue;
                }
                if (has_dq && (dq_state & 0xffe00000fffffffcULL) != 0) {
                    // Only keep re-checking if there is a pending workloop/mach event waiting for ownership to clear.
                    bool want = false;
                    for (const auto& kn : q.soft) if (kn.pending && kn.enabled) { want = true; break; }
                    if (!want) {
                        for (const auto& kn : q.mach) {
                            if (!kn.enabled) continue;
                            ipc::Entry* e = t.space.find(kn.name);
                            if (mach_knote_matches(kn, e) && (e->type & ipc::TYPE_RECEIVE) && !e->port->queue.empty()) { want = true; break; }
                        }
                    }
                    if (!want && !q.regs.empty()) want = true;
                    if (want) g_master_pending.insert(kqfd);
                    continue;
                }
                // Do not emit a stale EVFILT_WORKLOOP thread request if dq is no longer ENQUEUED (bit 0).
                if (has_dq && (dq_state & 1ULL) == 0) {
                    for (auto& kn : q.soft)
                        if (kn.filter == -17 && kn.pending) kn.pending = false;
                }
                kq_id = q.kq_id;
                soft_ready(q, out, 16);
                // Non-direct Mach knote poll: let libdispatch's kevent worker receive the message.
                for (auto& kn : q.mach) {
                    if (!kn.enabled || out.size() >= 16) continue;
                    if (t.mem && t.mem->is64 && (kn.udata >> 32) == 1 && (kn.udata & 1) == 0) {
                        uint64_t hdr[2] = {};
                        if (!t.mem->read((uint32_t)kn.udata, hdr, 16) || (hdr[0] >> 32) != 1) {
                            kn.enabled = false;
                            continue;
                        }
                        uint64_t owner = ~hdr[1];
                        if ((owner >> 32) == 1) {
                            uint32_t rc = 0;
                            if (!t.mem->read((uint32_t)owner + 8, &rc, 4) || (rc & 0x80000000u)) {
                                kn.enabled = false;
                                continue;
                            }
                        }
                    }
                    ipc::Entry* e = t.space.find(kn.name);
                    if (!mach_knote_matches(kn, e)) { if (kn.bound) kn.enabled = false; continue; }
                    ipc::Port* ready = nullptr;
                    if (e->type & ipc::TYPE_RECEIVE) { if (!e->port->queue.empty()) ready = e->port.get(); }
                    else if (e->type & ipc::TYPE_PORT_SET)
                        for (ipc::Port* p : e->pset->members) if (!p->queue.empty()) { ready = p; break; }
                    if (!ready) continue;
                    auto rn = t.space.rev.find(ready);
                    uint32_t rname = rn != t.space.rev.end() ? rn->second : kn.name;
                    GKevent ev{kn.name, kFiltMachPort, kn.flags, 0, (int64_t)(uint32_t)rname, kn.udata, 0, 0};
                    if (kn.fflags & kMachRcvMsg) {
                        ev.fflags = (uint32_t)ipc::RCV_TOO_LARGE;
                        ev.ext1 = ready->queue.front()->data.size() + 64;
                    }
                    out.push_back(ev);
                    if (kn.flags & (EV_ONESHOT | EV_DISPATCH)) kn.enabled = false;
                }
                int nh = hostio::kevent(kqfd, nullptr, 0, hev, 16, &zero);
                for (int i = 0; i < nh && out.size() < 16; i++) {
                    if (hev[i].filter == EVFILT_USER && hev[i].ident == kReadyIdent) continue;
                    uint64_t ident = hev[i].ident;
                    if (fd_filter(hev[i].filter)) {
                        auto rit = std::find_if(q.regs.begin(), q.regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                        if (rit != q.regs.end()) ident = (uint32_t)rit->gfd;
                    }
                    GKevent e{ident, hev[i].filter, (uint16_t)(hev[i].flags & ~EV_RECEIPT), hev[i].fflags, (int64_t)hev[i].data, (uint64_t)(uintptr_t)hev[i].udata};
                    out.push_back(e);
                }
                if (!out.empty()) q.in_flight = true;
            }
            if (!out.empty()) {
                std::vector<uint8_t> raw(out.size() * 72);
                for (size_t i = 0; i < out.size(); i++) pack_kev_qos(out[i], raw.data() + i * 72);
                workq_dispatch_kevents(k, t, kqfd, kq_id, raw.data(), (uint32_t)out.size());
            }
        }
    }
}

void start_wq_kq_pump(Kernel& k, Task& t, int kqfd) {
    bool launch = false;
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (g_master_kq < 0) {
            g_master_kq = hostio::kqueue();
            if (g_master_kq >= 0) {
                struct kevent ev;
                EV_SET(&ev, kWakeIdent, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
                hostio::kevent(g_master_kq, &ev, 1, nullptr, 0, nullptr);
            }
        }
        auto it = g_kqs.find(kqfd);
        if (it == g_kqs.end()) return;
        if (!it->second.pump) {
            it->second.pump = true;
            int watch_fd = it->second.w >= 0 ? it->second.w : kqfd;
            if (g_master_kq >= 0 && watch_fd >= 0) {
                struct kevent ev;
                EV_SET(&ev, (uintptr_t)watch_fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, (void*)(intptr_t)kqfd);
                hostio::kevent(g_master_kq, &ev, 1, nullptr, 0, nullptr);
            }
        }
        wake_master_locked(kqfd);
        if (!g_master_started && g_master_kq >= 0) {
            g_master_started = true;
            launch = true;
        }
    }
    if (launch) std::thread([&k]() { run_master_wq_pump(k); }).detach();
}

}  // namespace

Ret sys_kevent_qos_common(Kernel& k, const uint32_t* a, bool by_id) {
    // kevent_qos(fd, changelist, nchanges, eventlist, nevents, data_out, data_available, flags)
    // kevent_id(id, changelist, nchanges, eventlist, nevents, data_out, data_available, flags)
    const int32_t gfd = (int32_t)a[0];
    const uint64_t kqid = k.cpu().is64() ? k.cpu().xreg(0) : (uint64_t)a[0];
    const uint32_t chg_addr = a[1];
    const uint32_t nchanges = a[2];
    const uint32_t ev_addr = a[3];
    const uint32_t nevents = a[4];
    const uint32_t flags = k.cpu().is64() ? (uint32_t)k.cpu().xreg(7) : a[7];

    int kqfd = -1;
    bool is_wq = !by_id && ((gfd == -1) || (flags & kKevFlagWorkq));
    if (by_id) {
        kqfd = ensure_id_kq(k, k.task(), kqid);
        if (kqfd < 0) return Ret::fail(ENOMEM);
    } else if (is_wq) {
        kqfd = ensure_wq_kq(k, k.task());
        if (kqfd < 0) return Ret::fail(ENOMEM);
    } else {
        FileRef kqf = k.task().fds.get(gfd);
        if (!kqf || !kqf->kqueue) return Ret::fail(EBADF);
        kqfd = kqf->fd;
    }

    std::vector<GKevent> out;
    std::vector<GKevent> sync_waits;
    int32_t fatal = 0;
    auto emit = [&](const GKevent& ev, int32_t err) {
        if (out.size() < nevents) { out.push_back(ev); return true; }
        if (err) fatal = err;
        return err == 0;
    };

    for (uint32_t i = 0; i < nchanges && !fatal; i++) {
        GKevent c;
        if (!read_kev_qos(k, chg_addr, i, c)) return Ret::fail(EFAULT);
        if (k.trace) fprintf(stderr, "[kq_qos] %d/t%llu chg ident 0x%llx filter %d flags 0x%x fflags 0x%x udata 0x%llx qos 0x%x\n",
                             k.task().pid, (unsigned long long)k.thread().tid, (unsigned long long)c.ident, c.filter, c.flags, c.fflags, (unsigned long long)c.udata, c.qos);
        if (c.filter == kFiltMachPort) {
            int32_t err = 0;
            std::shared_ptr<ipc::Port> bp;
            std::shared_ptr<ipc::PortSet> bps;
            if (!(c.flags & EV_DELETE)) {
                std::lock_guard<std::mutex> lk(k.ipc.mu);
                ipc::Entry* e = k.task().space.find((uint32_t)c.ident);
                if (e) {
                    if (e->type & ipc::TYPE_PORT_SET) bps = e->pset;
                    else if (e->type & ipc::TYPE_RECEIVE) bp = e->port;
                }
            }
            {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].mach;
                bool udata_spec = (c.flags & kEvUdataSpecific) != 0;
                auto it = std::find_if(v.begin(), v.end(), [&](const MachKnote& n) {
                    return n.name == c.ident && (!udata_spec || n.udata == c.udata);
                });
                if (c.flags & EV_DELETE) { if (it != v.end()) v.erase(it); else err = ENOENT; }
                else {
                    if (it == v.end()) {
                        if (!(c.flags & EV_ADD)) err = ENOENT;
                        else { v.push_back(MachKnote{(uint32_t)c.ident, c.flags, c.fflags, c.udata, true}); it = v.end() - 1; }
                    }
                    if (!err) {
                        it->udata = c.udata;
                        it->fflags = c.fflags;
                        it->ext0 = c.ext0;
                        it->ext1 = c.ext1;
                        it->direct = (c.fflags & kMachRcvMsg) != 0 && c.ext0 != 0;
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | kEvUdataSpecific);
                        if (bp || bps) {
                            it->bound_port = bp; it->bound_pset = bps;
                            it->is_pset = (bps != nullptr); it->bound = true;
                        }
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    }
                }
            }
            if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
            continue;
        }
        if (c.filter == EVFILT_PROC || c.filter == EVFILT_SIGNAL || c.filter == kEVFILT_VM ||
            c.filter == -14 /* EVFILT_MEMORYSTATUS */ || c.filter == -17 /* EVFILT_WORKLOOP */) {
            if (c.filter == -17 && (c.fflags & 0x8 /* NOTE_WL_SYNC_WAKE */)) {
                bool wake = false;
                std::shared_ptr<std::condition_variable> pcv;
                uint32_t self_kp = k.thread().wq_kport;
                if (!self_kp) {
                    std::lock_guard<std::mutex> lk(k.ipc.mu);
                    auto rit = k.task().space.rev.find(k.thread().port.get());
                    if (rit != k.task().space.rev.end()) self_kp = rit->second;
                }
                {
                    std::lock_guard<std::mutex> g(g_mu);
                    auto qit = g_kqs.find(kqfd);
                    if (qit != g_kqs.end()) {
                        auto& ew = qit->second.wl_early_wakes;
                        auto& wl = qit->second.wl_waiters;
                        auto it = (c.ident != 0)
                            ? std::find_if(wl.begin(), wl.end(), [&](Kq::WlSyncWaiter* w) { return w->ident == c.ident; })
                            : wl.begin();
                        if (it != wl.end()) {
                            (*it)->woken = true;
                            wl.erase(it);
                            wake = true;
                            qit->second.wl_handoff_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
                        } else if ((c.fflags & 0x20 /* NOTE_WL_END_OWNERSHIP */) && (c.ident == 0 || c.ident == self_kp)) {
                            if (c.ident != 0) ew.erase(std::remove(ew.begin(), ew.end(), c.ident), ew.end());
                            qit->second.wl_handoff_until = {};
                            if (qit->second.pump) wake_master_locked(kqfd);
                            pcv = qit->second.pump_cv;
                        } else {
                            if (c.ident != 0 && std::find(ew.begin(), ew.end(), c.ident) == ew.end())
                                ew.push_back(c.ident);
                            qit->second.wl_handoff_until = {};
                            if (qit->second.pump) wake_master_locked(kqfd);
                            pcv = qit->second.pump_cv;
                        }
                    }
                }
                if (wake) g_wl_cv.notify_all();
                if (pcv) pcv->notify_one();
                if ((c.flags & EV_RECEIPT) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, 0, c.udata}, 0)) break;
                continue;
            }
            if (c.filter == -17 && (c.fflags & 0x4 /* NOTE_WL_SYNC_WAIT */)) {
                sync_waits.push_back(c);
                if ((c.flags & EV_RECEIPT) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, 0, c.udata}, 0)) break;
                continue;
            }
            int32_t err = 0;
            bool wake_now = false;
            if (c.filter == EVFILT_PROC && (c.flags & EV_ADD)) {
                std::lock_guard<std::mutex> g(k.ipc.mu);
                Task* t = k.find_task((int)(uint32_t)c.ident);
                if (!t || t->zombie) err = ESRCH;
            }
            if (!err) {
                std::lock_guard<std::mutex> g(g_mu);
                auto& v = g_kqs[kqfd].soft;
                auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) { return n.filter == c.filter && n.ident == c.ident; });
                if ((c.flags & EV_DELETE) && !(c.filter == -17 && (c.flags & EV_ADD))) { if (it != v.end()) v.erase(it); else if (c.filter != -17) err = ENOENT; }
                else {
                    if (it == v.end() && (c.flags & EV_ADD)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                    if (it != v.end()) {
                        it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                        if (c.filter == kEVFILT_VM) it->flags |= EV_CLEAR;
                        it->fflags = c.fflags;
                        it->udata = c.udata;
                        if (c.flags & EV_DISABLE) it->enabled = false;
                        if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                        // EVFILT_WORKLOOP with NOTE_WL_THREAD_REQUEST (0x1): trigger workloop servicer immediately.
                        if (c.filter == -17 && (c.fflags & 0x1) && it->enabled) {
                            it->pending = true;
                            it->pend_fflags = c.fflags;
                            it->data = c.data;
                            wake_now = true;
                        }
                        if (c.filter == -17 && (c.fflags & 0x22 /* NOTE_WL_END_OWNERSHIP */)) {
                            g_kqs[kqfd].wl_handoff_until = {};
                            if (g_kqs[kqfd].pump) wake_master_locked(kqfd);
                            wake_now = true;
                        }
                    } else if (c.filter == -17) {
                        // EVFILT_WORKLOOP metadata updates (NOTE_WL_UPDATE_QOS, NOTE_WL_END_OWNERSHIP, etc.)
                        // without EV_ADD succeed even when no thread-request knote is currently registered.
                        if (c.fflags & 0x22 /* NOTE_WL_END_OWNERSHIP */) {
                            g_kqs[kqfd].wl_handoff_until = {};
                            if (g_kqs[kqfd].pump) wake_master_locked(kqfd);
                            wake_now = true;
                        }
                        err = 0;
                    } else err = ENOENT;
                }
            }
            if (wake_now) wake_one(kqfd);
            if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
            continue;
        }
        uintptr_t ident = c.ident;
        if (fd_filter(c.filter)) {
            int h = (c.ident >> 32) ? -1 : k.hfd((uint32_t)c.ident);
            if (h < 0) {
                if (c.flags & EV_DELETE) {
                    if ((c.flags & EV_RECEIPT) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, 0, c.udata}, 0)) break;
                    continue;
                }
                if (!emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, EBADF, c.udata}, EBADF)) break;
                continue;
            }
            ident = (uintptr_t)h;
        }
        struct kevent hc;
        uint16_t hflags = (c.flags & ~(kEvUdataSpecific | 0x0200u /* EV_VANISHED */)) | EV_RECEIPT;
        uint32_t hfflags = (c.filter == EVFILT_TIMER) ? (c.fflags & ~(0x10u /* NOTE_LEEWAY */ | 0x80u /* NOTE_MACH_CONTINUOUS_TIME */)) : c.fflags;
        EV_SET(&hc, ident, c.filter, hflags, hfflags, c.data, (void*)(uintptr_t)c.udata);
        struct kevent res;
        struct timespec zero = {0, 0};
        int n = hostio::kevent(kqfd, &hc, 1, &res, 1, &zero);
        int32_t err = (n == 1 && (res.flags & EV_ERROR)) ? (int32_t)res.data : (n < 0 ? errno : 0);
        if ((c.flags & EV_DELETE) && err == ENOENT) err = 0;
        if (fd_filter(c.filter)) {
            std::lock_guard<std::mutex> g(g_mu);
            auto& regs = g_kqs[kqfd].regs;
            auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.gfd == (int)(uint32_t)c.ident && r.filter == c.filter; });
            if (c.flags & EV_DELETE) { if (it != regs.end()) regs.erase(it); }
            else if (!err) {
                if (it == regs.end() && (c.flags & EV_ADD)) { regs.push_back(FdReg{(int)(uint32_t)c.ident, c.filter, (int)ident}); it = regs.end() - 1; }
                if (it != regs.end()) {
                    it->hfd = (int)ident;
                    it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                    it->fflags = c.fflags;
                    it->data = c.data;
                    it->udata = c.udata;
                    if (c.flags & EV_DISABLE) it->enabled = false;
                    else if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = true;
                }
            }
        }
        if ((err || (c.flags & EV_RECEIPT)) && !emit(GKevent{c.ident, c.filter, (uint16_t)EV_ERROR, 0, err, c.udata}, err)) break;
    }

    auto write_out = [&]() {
        for (size_t i = 0; i < out.size(); i++) {
            uint8_t b[72];
            pack_kev_qos(out[i], b);
            uint32_t dst = (flags & kKevFlagStackEvents) ? (ev_addr - (uint32_t)(i + 1) * 72) : (ev_addr + (uint32_t)i * 72);
            k.mem().write(dst, b, 72);
        }
    };

    if (fatal) { write_out(); return Ret::fail(fatal); }
    if (nchanges) {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::lock_guard<std::mutex> g(g_mu);
        if (mach_any(g_kqs[kqfd])) trigger(kqfd, kReadyIdent);
    }
    if ((is_wq || by_id) && nchanges) start_wq_kq_pump(k, k.task(), kqfd);
    for (const auto& sw : sync_waits) {
        std::unique_lock<std::mutex> g(g_mu);
        auto qit = g_kqs.find(kqfd);
        if (qit == g_kqs.end() || k.task().exiting) break;
        const bool discover = (sw.fflags & 0x80) != 0;
        auto& ew = qit->second.wl_early_wakes;
        auto ewit = std::find(ew.begin(), ew.end(), sw.ident);
        if (ewit != ew.end()) {
            ew.erase(ewit);
            if (k.trace) fprintf(stderr, "[wl_sync] t%llu kqfd=%d ident=0x%llx SKIP(early_wake)\n", (unsigned long long)k.thread().tid, kqfd, (unsigned long long)sw.ident);
            qit->second.wl_handoff_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
            continue;
        }
        // NOTE_WL_SYNC_WAIT only returns when the current owner explicitly transfers
        // ownership to this waiter via NOTE_WL_SYNC_WAKE(sw.ident).
        Kq::WlSyncWaiter waiter{sw.ident, discover, false};
        qit->second.wl_waiters.push_back(&waiter);
        for (;;) {
            qit = g_kqs.find(kqfd);
            if (waiter.woken || qit == g_kqs.end() || k.task().exiting) {
                if (qit != g_kqs.end()) {
                    auto& wl = qit->second.wl_waiters;
                    wl.erase(std::remove(wl.begin(), wl.end(), &waiter), wl.end());
                }
                break;
            }
            g_wl_cv.wait_for(g, std::chrono::milliseconds(50));
        }
    }
    if (nevents == 0 || !out.empty() || (flags & kKevFlagErrorEvents)) { write_out(); return Ret::ok((int64_t)out.size()); }

    // Fetch ready events (immediate or blocking).
    bool immediate = (flags & kKevFlagImmediate) != 0;
    Task& t = k.task();
    while (out.empty() && !t.exiting && !k.thread().kicked) {
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            std::lock_guard<std::mutex> g(g_mu);
            soft_ready(g_kqs[kqfd], out, nevents);
            mach_ready(k, g_kqs[kqfd], out, nevents, lk);
        }
        if (out.size() < nevents) {
            struct timespec zero = {0, 0};
            std::vector<struct kevent> hev(nevents - out.size());
            int n = hostio::kevent(kqfd, nullptr, 0, hev.data(), (int)hev.size(), &zero);
            for (int i = 0; i < n; i++) {
                if (hev[i].filter == EVFILT_USER && hev[i].ident == kReadyIdent) continue;
                uint64_t ident = hev[i].ident;
                if (fd_filter(hev[i].filter)) {
                    std::lock_guard<std::mutex> g(g_mu);
                    auto& regs = g_kqs[kqfd].regs;
                    auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.hfd == (int)hev[i].ident && r.filter == hev[i].filter; });
                    if (it != regs.end()) ident = (uint32_t)it->gfd;
                }
                out.push_back(GKevent{ident, hev[i].filter, (uint16_t)(hev[i].flags & ~EV_RECEIPT), hev[i].fflags, (int64_t)hev[i].data, (uint64_t)(uintptr_t)hev[i].udata});
            }
        }
        if (!out.empty() || immediate || t.exiting || k.thread().kicked) break;
        int w;
        { std::lock_guard<std::mutex> g(g_mu); w = g_kqs[kqfd].w; }
        struct kevent wev[4];
        if (w >= 0) hostio::kevent(w, nullptr, 0, wev, 4, nullptr);
        else { struct timespec ts = {0, 50000000}; hostio::kevent(kqfd, nullptr, 0, wev, 0, &ts); }
    }
    write_out();
    return Ret::ok((int64_t)out.size());
}

Ret sys_kevent_qos(Kernel& k, const uint32_t* a) { return sys_kevent_qos_common(k, a, false); }
Ret sys_kevent_id(Kernel& k, const uint32_t* a) { return sys_kevent_qos_common(k, a, true); }

void kq_servicer_done(int kqfd) {
    bool has_waiters = false;
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_kqs.find(kqfd);
        if (it != g_kqs.end()) {
            it->second.in_flight = false;
            has_waiters = !it->second.wl_waiters.empty();
            if (it->second.w >= 0) trigger(it->second.w, kWakeIdent);
            if (it->second.pump) wake_master_locked(kqfd);
        }
    }
    if (has_waiters) g_wl_cv.notify_all();
}

void kq_apply_workq_changes(Kernel& k, int kqfd, uint32_t chg_addr, uint32_t nchanges) {
    if (kqfd < 0 || !chg_addr || !nchanges) return;
    if (nchanges > 64) nchanges = 64;
    bool wake_now = false;
    for (uint32_t i = 0; i < nchanges; i++) {
        GKevent c;
        if (!read_kev_qos(k, chg_addr, i, c)) break;
        if (k.trace) fprintf(stderr, "[kq_wqret] %d/t%llu kqfd=%d ident 0x%llx filter %d flags 0x%x fflags 0x%x udata 0x%llx\n",
                             k.task().pid, (unsigned long long)k.thread().tid, kqfd, (unsigned long long)c.ident, c.filter, c.flags, c.fflags, (unsigned long long)c.udata);
        if (c.filter == kFiltMachPort) {
            std::shared_ptr<ipc::Port> bp;
            std::shared_ptr<ipc::PortSet> bps;
            if (!(c.flags & EV_DELETE)) {
                std::lock_guard<std::mutex> lk(k.ipc.mu);
                ipc::Entry* e = k.task().space.find((uint32_t)c.ident);
                if (e) {
                    if (e->type & ipc::TYPE_PORT_SET) bps = e->pset;
                    else if (e->type & ipc::TYPE_RECEIVE) bp = e->port;
                }
            }
            std::lock_guard<std::mutex> g(g_mu);
            auto qit = g_kqs.find(kqfd);
            if (qit == g_kqs.end()) break;
            auto& v = qit->second.mach;
            bool udata_spec = (c.flags & kEvUdataSpecific) != 0;
            auto it = std::find_if(v.begin(), v.end(), [&](const MachKnote& n) {
                return n.name == c.ident && (!udata_spec || n.udata == c.udata);
            });
            if (c.flags & EV_DELETE) { if (it != v.end()) v.erase(it); }
            else {
                if (it == v.end() && (c.flags & EV_ADD)) {
                    v.push_back(MachKnote{(uint32_t)c.ident, c.flags, c.fflags, c.udata, true});
                    it = v.end() - 1;
                }
                if (it != v.end()) {
                    it->udata = c.udata;
                    it->fflags = c.fflags;
                    it->ext0 = c.ext0;
                    it->ext1 = c.ext1;
                    it->direct = (c.fflags & kMachRcvMsg) != 0 && c.ext0 != 0;
                    it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH | kEvUdataSpecific);
                    if (bp || bps) {
                        it->bound_port = bp; it->bound_pset = bps;
                        it->is_pset = (bps != nullptr); it->bound = true;
                    }
                    if (c.flags & EV_DISABLE) it->enabled = false;
                    if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                }
            }
        } else if (c.filter == EVFILT_PROC || c.filter == EVFILT_SIGNAL || c.filter == kEVFILT_VM ||
                   c.filter == -14 || c.filter == -17) {
            if (c.filter == -17 && (c.fflags & 0x8 /* NOTE_WL_SYNC_WAKE */)) {
                bool wake = false;
                std::shared_ptr<std::condition_variable> pcv;
                uint32_t self_kp = k.thread().wq_kport;
                if (!self_kp) {
                    std::lock_guard<std::mutex> lk(k.ipc.mu);
                    auto rit = k.task().space.rev.find(k.thread().port.get());
                    if (rit != k.task().space.rev.end()) self_kp = rit->second;
                }
                {
                    std::lock_guard<std::mutex> g(g_mu);
                    auto qit = g_kqs.find(kqfd);
                    if (qit != g_kqs.end()) {
                        auto& ew = qit->second.wl_early_wakes;
                        auto& wl = qit->second.wl_waiters;
                        auto it = (c.ident != 0)
                            ? std::find_if(wl.begin(), wl.end(), [&](Kq::WlSyncWaiter* w) { return w->ident == c.ident; })
                            : wl.begin();
                        if (it != wl.end()) {
                            (*it)->woken = true;
                            wl.erase(it);
                            wake = true;
                            qit->second.wl_handoff_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
                        } else if ((c.fflags & 0x20 /* NOTE_WL_END_OWNERSHIP */) && (c.ident == 0 || c.ident == self_kp)) {
                            if (c.ident != 0) ew.erase(std::remove(ew.begin(), ew.end(), c.ident), ew.end());
                            qit->second.wl_handoff_until = {};
                            if (qit->second.pump) wake_master_locked(kqfd);
                            pcv = qit->second.pump_cv;
                        } else {
                            if (c.ident != 0 && std::find(ew.begin(), ew.end(), c.ident) == ew.end())
                                ew.push_back(c.ident);
                            qit->second.wl_handoff_until = {};
                            if (qit->second.pump) wake_master_locked(kqfd);
                            pcv = qit->second.pump_cv;
                        }
                    }
                }
                if (wake) g_wl_cv.notify_all();
                if (pcv) pcv->notify_one();
                continue;
            }
            std::lock_guard<std::mutex> g(g_mu);
            auto qit = g_kqs.find(kqfd);
            if (qit == g_kqs.end()) break;
            auto& v = qit->second.soft;
            auto it = std::find_if(v.begin(), v.end(), [&](const SoftKnote& n) { return n.filter == c.filter && n.ident == c.ident; });
            if ((c.flags & EV_DELETE) && !(c.filter == -17 && (c.flags & EV_ADD))) {
                if (it != v.end()) {
                    // soft_ready() cleared it->pending when this servicer started; if it->pending is
                    // true again, another thread posted a new NOTE_WL_THREAD_REQUEST while we ran.
                    if (c.filter == -17 && it->pending) wake_now = true;
                    else v.erase(it);
                }
            }
            else {
                if (it == v.end() && (c.flags & EV_ADD)) { v.push_back(SoftKnote{c.filter, c.ident}); it = v.end() - 1; }
                if (it != v.end()) {
                    it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                    it->fflags = c.fflags;
                    it->udata = c.udata;
                    if (c.flags & EV_DISABLE) it->enabled = false;
                    if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = !(c.flags & EV_DISABLE);
                    if (c.filter == -17 && (c.fflags & 0x1) && it->enabled) {
                        it->pending = true;
                        it->pend_fflags = c.fflags;
                        it->data = c.data;
                        wake_now = true;
                    }
                }
            }
        } else {
            uintptr_t ident = c.ident;
            if (fd_filter(c.filter)) {
                int h = (c.ident >> 32) ? -1 : k.hfd((uint32_t)c.ident);
                if (h < 0) continue;
                ident = (uintptr_t)h;
            }
            struct kevent hc, res;
            struct timespec zero = {0, 0};
            uint32_t hfflags = (c.filter == EVFILT_TIMER) ? (c.fflags & ~(0x10u /* NOTE_LEEWAY */ | 0x80u /* NOTE_MACH_CONTINUOUS_TIME */)) : c.fflags;
            EV_SET(&hc, ident, c.filter, (c.flags & ~(kEvUdataSpecific | 0x0200u /* EV_VANISHED */)) | EV_RECEIPT, hfflags, c.data, (void*)(uintptr_t)c.udata);
            int n = hostio::kevent(kqfd, &hc, 1, &res, 1, &zero);
            int32_t err = (n == 1 && (res.flags & EV_ERROR)) ? (int32_t)res.data : (n < 0 ? errno : 0);
            if (fd_filter(c.filter)) {
                std::lock_guard<std::mutex> g(g_mu);
                auto qit = g_kqs.find(kqfd);
                if (qit != g_kqs.end()) {
                    auto& regs = qit->second.regs;
                    auto it = std::find_if(regs.begin(), regs.end(), [&](const FdReg& r) { return r.gfd == (int)(uint32_t)c.ident && r.filter == c.filter; });
                    if (c.flags & EV_DELETE) { if (it != regs.end()) regs.erase(it); }
                    else if (!err) {
                        if (it == regs.end() && (c.flags & EV_ADD)) { regs.push_back(FdReg{(int)(uint32_t)c.ident, c.filter, (int)ident}); it = regs.end() - 1; }
                        if (it != regs.end()) {
                            it->hfd = (int)ident;
                            it->flags = c.flags & (EV_ONESHOT | EV_CLEAR | EV_DISPATCH);
                            it->fflags = c.fflags;
                            it->data = c.data;
                            it->udata = c.udata;
                            if (c.flags & EV_DISABLE) it->enabled = false;
                            else if (c.flags & (EV_ENABLE | EV_ADD)) it->enabled = true;
                        }
                    }
                }
            }
        }
    }
    if (wake_now) wake_one(kqfd);
}

Ret sys_kevent64_ios6(Kernel& k, const uint32_t* a) { return sys_kevent64(k, a); }

void kqueue_closed(int fd) {
    std::shared_ptr<std::condition_variable> pcv;
    {
        std::lock_guard<std::mutex> g(g_mu);
        auto it = g_kqs.find(fd);
        if (it == g_kqs.end()) return;
        pcv = it->second.pump_cv;
        g_master_pending.erase(fd);
        if (it->second.w >= 0) hostio::close(it->second.w);
        g_kqs.erase(it);
    }
    g_wl_cv.notify_all();
    if (pcv) pcv->notify_all();
}

void kq_fd_closed(FdTable* fdt, int gfd, int hostfd) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.fdt != fdt) continue;
        for (size_t i = 0; i < kq.regs.size();) {
            FdReg r = kq.regs[i];
            if (r.gfd != gfd) { i++; continue; }
            kq.regs.erase(kq.regs.begin() + i);
            if (r.hfd != hostfd) continue;
            bool shared = std::any_of(kq.regs.begin(), kq.regs.end(), [&](const FdReg& o) { return o.hfd == r.hfd && o.filter == r.filter; });
            if (shared) continue;   // a dup of the same host file is still registered for this filter
            struct kevent d;
            EV_SET(&d, (uintptr_t)r.hfd, r.filter, EV_DELETE, 0, 0, nullptr);
            hostio::kevent(fd, &d, 1, nullptr, 0, nullptr);
        }
    }
}

int kq_host_fd_replaced(int hostfd) {
    std::lock_guard<std::mutex> g(g_mu);
    int n = 0;
    for (auto& [fd, kq] : g_kqs)
        for (auto& r : kq.regs) {
            if (r.hfd != hostfd) continue;
            // dup2 closed the old file, which took its knotes with it. A dup sharing this host fd and filter
            // registers the same knote: the last registration wins, as it does on the host.
            struct kevent ev;
            EV_SET(&ev, (uintptr_t)r.hfd, r.filter, EV_ADD | r.flags | (r.enabled ? 0 : EV_DISABLE), r.fflags, r.data,
                   (void*)(uintptr_t)r.udata);
            if (hostio::kevent(fd, &ev, 1, nullptr, 0, nullptr) == 0) n++;
        }
    return n;
}

void kq_post_signal(Task& t, int sig) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        if (kq.owner != &t) continue;
        bool hit = false;
        for (auto& kn : kq.soft)
            if (kn.filter == EVFILT_SIGNAL && kn.ident == (uint32_t)sig) { kn.pending = true; kn.data++; hit = true; }
        if (hit) wake_one(fd);
    }
}

void kq_post_proc(int pid, uint32_t note, int32_t data) {
    std::lock_guard<std::mutex> g(g_mu);
    for (auto& [fd, kq] : g_kqs) {
        bool hit = false;
        for (auto& kn : kq.soft)
            if (kn.filter == EVFILT_PROC && kn.ident == (uint32_t)pid && (kn.fflags & note)) {
                kn.pending = true; kn.pend_fflags |= note; kn.data = data; hit = true;
            }
        if (hit) wake_one(fd);
    }
}

int kq_post_vm_pressure(const Task* only) {
    std::lock_guard<std::mutex> g(g_mu);
    int n = 0;
    for (auto& [fd, kq] : g_kqs) {
        if (only && kq.owner != only) continue;
        bool hit = false;
        for (auto& kn : kq.soft)   // xnu filt_vm: NOTE_VM_PRESSURE for knotes that asked for it
            if (kn.filter == kEVFILT_VM && (kn.fflags & kNOTE_VM_PRESSURE)) {
                kn.pending = true; kn.pend_fflags |= kNOTE_VM_PRESSURE; hit = true;
            }
        if (hit) { wake_one(fd); n++; }
    }
    return n;
}

void kq_wake_all() {
    wake_all();
    std::vector<std::shared_ptr<std::condition_variable>> cvs;
    {
        std::lock_guard<std::mutex> g(g_mu);
        for (auto& [fd, q] : g_kqs)
            if (q.pump_cv) cvs.push_back(q.pump_cv);
    }
    g_wl_cv.notify_all();
    for (auto& cv : cvs) cv->notify_all();
}

void kq_dump_stuck(const Task& t) {
    std::lock_guard<std::mutex> g(g_mu);
    for (const auto& [fd, q] : g_kqs) {
        if (q.owner != &t) continue;
        bool has_q = false;
        for (const auto& kn : q.mach) {
            auto eit = t.space.names.find(kn.name);
            if (eit != t.space.names.end() && (eit->second.type & ipc::TYPE_RECEIVE) && eit->second.port && !eit->second.port->queue.empty()) has_q = true;
        }
        if (!q.in_flight && !has_q) continue;
        uint64_t dq_state = 0;
        if (q.kq_id && t.mem && t.mem->is64 && (q.kq_id >> 32) == 1)
            t.mem->read((uint32_t)q.kq_id + 0x38, &dq_state, 8);
        fprintf(stderr, "[dump_kq] pid %d (%s) kqfd=%d kq_id=0x%llx in_flight=%d dq_state=0x%llx",
                t.pid, t.exe.c_str(), fd, (unsigned long long)q.kq_id, q.in_flight ? 1 : 0, (unsigned long long)dq_state);
        for (const auto& kn : q.mach) {
            auto eit = t.space.names.find(kn.name);
            const ipc::Entry* e = eit != t.space.names.end() ? &eit->second : nullptr;
            size_t qs = (e && (e->type & ipc::TYPE_RECEIVE) && e->port) ? e->port->queue.size() : 0;
            if (qs || !kn.enabled)
                fprintf(stderr, " mach(0x%x en=%d fl=0x%x q=%zu)", kn.name, kn.enabled ? 1 : 0, kn.flags, qs);
        }
        fprintf(stderr, "\n");
    }
}

void register_bsd_kqueue(SyscallTable& t) {
    t.bsd[362] = sys_kqueue;
    t.bsd[363] = sys_kevent;
}

}  // namespace kern
