// Kernel workqueues for iOS 4's libSystem (xnu-1504 item-queue protocol).
//
// libSystem keeps its own per-priority work item lists and hands items to the kernel with
// workq_kernreturn(WQOPS_QUEUE_ADD, item, affinity, prio). The kernel runs each item on a
// workqueue thread, entering the registered wqthread entry (start_wqthread -> _pthread_wqthread):
//   r0 = pthread self (top of the new stack), r1 = thread port, r2 = stack base (above the guard),
//   r3 = item, r4 = reuse (0 = fresh thread, 1 = recycled), sp = self.
// When the item is done the thread calls WQOPS_THREAD_RETURN: the kernel either re-enters
// wqthread with the next item (reuse = 1, same stack) or parks the thread.
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <memory>

#include "kern/kernel.h"
#include "kern/abi64.h"
#include "profile/profile.h"

namespace kern {
namespace {

constexpr int kQueueAdd = 1, kQueueRemove = 2, kThreadReturn = 4, kSetConc = 8;
// iOS 6 'new SPI' (xnu-2107): the kernel is asked for threads (no item); each runs libdispatch's
// worker once with flags = NEWSPI | priority index | REUSE.
constexpr int kQueueNewSpiSupp = 0x10, kQueueReqThreads = 0x20;
constexpr uint32_t kFlagReuse = 0x20000, kFlagNewSpi = 0x40000, kFlagKevent = 0x00080000, kFlagTsdBaseSet = 0x200000, kFlagWorkloop = 0x00400000;
constexpr int kThreadKeventReturn = 0x40, kThreadWorkloopReturn = 0x100;
constexpr uint32_t kStackSize = 512 * 1024;
constexpr int kMaxWqThreads = 512;   // WORKQUEUE_MAXTHREADS
constexpr int kWqNumPrios = 4;       // WORKQUEUE_NUMPRIOS
constexpr uint32_t kWqOvercommit = 0x10000;   // WORKQUEUE_OVERCOMMIT
// iOS 8 (libpthread-105 kext, t.wq_fineprio): a request's priority is a pthread_priority_t. Queued as
// (bucket index << 8) | qos_class_t value | WORKQUEUE_OVERCOMMIT: the index orders pop_item (0 = user-interactive
// first), the rest is what _setup_wqthread passes in the flags (QoS class in the low bits, WQ_FLAG_THREAD_OVERCOMMIT).
constexpr uint32_t kFineIdxMask = 0xff00;
constexpr int kWqNumBuckets = 6;     // WORKQUEUE_NUM_BUCKETS
// _pthread_priority_get_qos_newest + pthread_priority_get_class_index (kern_policy.c): the QoS class bit -> (qos, index).
inline int fine_prio(uint32_t pp) {
    static const struct { uint32_t cbit; int qos, idx; } m[] = {
        {0x20, 0x21, 0}, {0x10, 0x19, 1}, {0x08, 0x15, 2}, {0x04, 0x11, 3}, {0x02, 0x09, 4}, {0x01, 0x05, 5}};
    uint32_t cbit = (pp >> 8) & 0xffff;
    for (auto& e : m) if (cbit == e.cbit) return e.idx << 8 | e.qos;
    return 2 << 8;   // unknown: the default band, QOS_CLASS_UNSPECIFIED
}
constexpr int kReducePoolSecs = 5;   // WQ_REDUCE_POOL_WINDOW_USECS
// uu_sigmask of a workqueue thread: everything blocked except the per-thread signals
// (xnu workq_threadmask = threadmask | sigcantmask); the thread kept at this on every return.
constexpr uint32_t kWqSigMask = ~0x11ff8u;

// Highest priority (lowest number) first, FIFO within a priority. Ipc::mu held.
bool pop_item(Task& t, uint32_t& item, int* prio = nullptr) {
    if (t.wq_items.empty()) return false;
    auto best = t.wq_items.begin();
    for (auto it = t.wq_items.begin(); it != t.wq_items.end(); ++it)
        if ((it->second & 0xffff) < (best->second & 0xffff)) best = it;
    item = best->first;
    if (prio) *prio = best->second;
    t.wq_items.erase(best);
    return true;
}

void enter_item(cpu::Cpu& c, const Thread& th, uint32_t entry, uint32_t item, uint32_t reuse, int prio = 0) {
    if (c.is64()) {   // A64 _pthread_wqthread(self, kport, stackaddr, item, flags) (kern/abi64.h)
        const bool ios13 = atoi(profile::os().version) >= 13;
        if (!reuse && ios13) {
            c.set_tls(th.wq_self + 0xe0);
            if (th.task && th.task->mem) {
                uint64_t self_va = abi64::va(th.wq_self), kp = th.wq_kport;
                th.task->mem->write(th.wq_self + 0xe0, &self_va, 8);
                th.task->mem->write(th.wq_self + 0xf8, &kp, 8);
            }
        }
        c.set_xreg(0, abi64::va(th.wq_self));
        c.set_xreg(1, th.wq_kport);
        c.set_xreg(2, abi64::va_or_null(th.wq_stack));
        c.set_xreg(3, abi64::va_or_null(item));
        uint32_t fl;
        if (ios13) {
            uint32_t idx = ((uint32_t)prio >> 8) & 0xff;
            uint32_t qos13 = 6 - (idx > 5 ? 2 : idx);   // 1..6 (THREAD_QOS_MAINTENANCE..USER_INTERACTIVE)
            uint32_t oc = (uint32_t)prio & kWqOvercommit;
            fl = kFlagNewSpi | kFlagTsdBaseSet | oc | 0x4000u | qos13 | (reuse ? kFlagReuse : 0);
        } else {
            fl = item == 0 ? (kFlagNewSpi | ((uint32_t)prio & ~kFineIdxMask) | (reuse ? kFlagReuse : 0)) : reuse;
        }
        c.set_xreg(4, fl);
        c.set_xreg(5, 0);
        c.set_xreg(31, abi64::va(th.wq_self - 0x40));
        c.set_xreg(30, 0);
        c.set_xreg(32, abi64::va(entry));
        return;
    }
    c.set_reg(0, th.wq_self);
    c.set_reg(1, th.wq_kport);
    c.set_reg(2, th.wq_stack);
    c.set_reg(3, item);
    c.set_reg(4, item == 0 ? (kFlagNewSpi | ((uint32_t)prio & ~kFineIdxMask) | (reuse ? kFlagReuse : 0)) : reuse);
    c.set_reg(13, th.wq_self);
    c.set_reg(14, 0);
    c.set_reg(15, entry & ~1u);
    c.set_cpsr(0x10 | ((entry & 1) ? 0x20 : 0));
}

void enter_kevents(cpu::Cpu& c, Task& t, const Thread& th, uint32_t entry, uint64_t kq_id, const std::vector<uint8_t>& raw, uint32_t reuse) {
    const uint32_t nbytes = (uint32_t)raw.size();
    const uint32_t count = nbytes / 72;
    // libdispatch writes deferred kevent_qos_s updates upward from keventlist before WQOPS_THREAD_WORKLOOP_RETURN.
    // Reserve 16 KB below th.wq_self so event[2+] never overwrites self->sig at th.wq_self + 0.
    const uint32_t reserve = (nbytes + 64 > 0x4000u) ? (nbytes + 64) : 0x4000u;
    const uint32_t kev_off = (th.wq_self - reserve) & ~15u;
    if (t.mem) {
        if (nbytes) t.mem->write(kev_off, raw.data(), nbytes);
        // For WQ_FLAG_THREAD_WORKLOOP, _pthread_wqthread passes (keventlist - 8) as uint64_t *wlh_id.
        t.mem->write(kev_off - 8, &kq_id, 8);
    }
    if (c.is64()) {
        if (!reuse) {
            c.set_tls(th.wq_self + 0xe0);
            if (t.mem) {
                uint64_t self_va = abi64::va(th.wq_self), kp = th.wq_kport;
                t.mem->write(th.wq_self + 0xe0, &self_va, 8);
                t.mem->write(th.wq_self + 0xf8, &kp, 8);
            }
        }
        // iOS 13 _pthread_wqthread(self, kport, stackaddr, keventlist, flags, nevents)
        c.set_xreg(0, abi64::va(th.wq_self));
        c.set_xreg(1, th.wq_kport);
        c.set_xreg(2, abi64::va(th.wq_stack));
        c.set_xreg(3, abi64::va(kev_off));
        const uint32_t mode = kq_id ? kFlagWorkloop : kFlagKevent;
        c.set_xreg(4, mode | kFlagTsdBaseSet | 0x4004u | (reuse ? kFlagReuse : 0));
        c.set_xreg(5, count);
        c.set_xreg(31, abi64::va((kev_off - 16) & ~15u));
        c.set_xreg(30, 0);
        c.set_xreg(32, abi64::va(entry));
        return;
    }
    c.set_reg(0, th.wq_self);
    c.set_reg(1, th.wq_kport);
    c.set_reg(2, kev_off);
    c.set_reg(3, count);
    c.set_reg(4, (kq_id ? kFlagWorkloop : kFlagKevent) | 0x15u | (reuse ? kFlagReuse : 0));
    c.set_reg(13, kev_off - 16);
    c.set_reg(14, 0);
    c.set_reg(15, entry & ~1u);
    c.set_cpsr(0x10 | ((entry & 1) ? 0x20 : 0));
}

bool spawn_wq_kevent_thread(Kernel& k, Task& t, int kqfd, uint64_t kq_id, std::vector<uint8_t> raw) {
    if (!t.mem) return false;
    const uint32_t pg = t.mem->is64 ? 0x4000 : mem::kPageSize;
    uint32_t pth = (t.pthsize + pg - 1) & ~(pg - 1);
    uint32_t guard = pg;
    uint32_t total = guard + kStackSize + pth;
    int err = 0;
    uint32_t base = k.do_mmap(t, 0, total, 3, 0x1002, -1, 0, err);
    if (err || !base) return false;
    t.mem->protect(base, guard, 0);
    uint32_t self = base + guard + kStackSize, stack = base + guard, entry = t.wqthread;
    auto box = std::make_shared<Thread*>(nullptr);
    auto batch = std::make_shared<std::vector<uint8_t>>(std::move(raw));
    Thread* nt = k.create_thread(t, true, [&k, box, &t, entry, kq_id, batch](cpu::Cpu& c) {
        { std::lock_guard<std::mutex> lk(k.ipc.mu); }
        enter_kevents(c, t, **box, entry, kq_id, *batch, 0);
    });
    *box = nt;
    nt->wq = true;
    nt->sigmask = kWqSigMask;
    nt->wq_self = self;
    nt->wq_stack = stack;
    nt->wq_cur_kqfd = kqfd;
    nt->stk_lo = base; nt->stk_hi = self + pth;
    nt->port->srights++;
    nt->wq_kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    t.wq_threads++;
    return true;
}

// New workqueue thread for `item`. Ipc::mu held.
bool spawn_wq_thread(Kernel& k, Task& t, uint32_t item, int prio = 0) {
    const uint32_t pg = t.mem->is64 ? 0x4000 : mem::kPageSize;
    uint32_t pth = (t.pthsize + pg - 1) & ~(pg - 1);
    uint32_t guard = pg;
    int err;
    uint32_t base = k.do_mmap(t, 0, guard + kStackSize + pth, 3, 0x1002, -1, 0, err);
    if (err) return false;
    t.mem->protect(base, guard, 0);
    uint32_t self = base + guard + kStackSize, stack = base + guard, entry = t.wqthread;
    auto box = std::make_shared<Thread*>(nullptr);
    Thread* nt = k.create_thread(t, true, [&k, box, entry, item, prio](cpu::Cpu& c) {
        { std::lock_guard<std::mutex> lk(k.ipc.mu); }
        enter_item(c, **box, entry, item, 0, prio);
    });
    *box = nt;
    nt->wq = true;
    nt->sigmask = kWqSigMask;
    nt->wq_self = self;
    nt->wq_stack = stack;
    nt->stk_lo = base; nt->stk_hi = self + pth;
    nt->port->srights++;
    nt->wq_kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    t.wq_threads++;
    if (k.trace) fprintf(stderr, "[wq] %d new workqueue thread tid %llu for item 0x%x (self 0x%x)\n", t.pid, (unsigned long long)nt->tid, item, self);
    return true;
}

Ret sys_workq_open(Kernel& k, const uint32_t*) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task& t = k.task();
    if (!t.wqthread) return Ret::fail(EINVAL);
    t.wq_open = true;
    if (k.trace) fprintf(stderr, "[wq] %d workq_open\n", t.pid);
    return Ret::ok(0);
}

// workq_kernreturn(options, item, affinity, prio)
Ret sys_workq_kernreturn(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    Thread& me = k.thread();
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    if ((int)a[0] == kQueueNewSpiSupp) return Ret::ok(0);
    if ((int)a[0] == 0x80 /* WQOPS_SET_EVENT_MANAGER_PRIORITY */ ||
        (int)a[0] == 0x200 /* WQOPS_SHOULD_NARROW */ ||
        (int)a[0] == 0x400 /* WQOPS_SETUP_DISPATCH */) return Ret::ok(0);
    if ((int)a[0] == kQueueReqThreads || (int)a[0] == 0x800 /* WQOPS_QUEUE_REQTHREADS2 */) {
        if (!t.wqthread) return Ret::fail(EINVAL);
        // affinity = thread count, prio = priority [| WORKQUEUE_OVERCOMMIT] (xnu workq_kernreturn);
        // iOS 8: prio = pthread_priority_t, overcommit = _PTHREAD_PRIORITY_OVERCOMMIT_FLAG (bit 31).
        int reqcount = (int)a[2], pr_in = (int)(a[3] & ~kWqOvercommit);
        int rec = (int)(a[3] & (kWqOvercommit | 0xffff));
        if (t.wq_fineprio) {
            rec = fine_prio(a[3]) | ((a[3] & 0x80000000u) ? (int)kWqOvercommit : 0);
            pr_in = (rec >> 8) & 0xff;
            if (reqcount <= 0 || pr_in >= kWqNumBuckets) return Ret::fail(EINVAL);
        } else if (reqcount <= 0 || pr_in < 0 || pr_in >= kWqNumPrios) return Ret::fail(EINVAL);
        for (int i = 0; i < reqcount; i++) {
            t.wq_items.push_back({0u, rec});
            if ((int)t.wq_items.size() <= t.wq_idle) { k.ipc.cv.notify_key_one(&t.wq_items); continue; }
            if (t.wq_threads < kMaxWqThreads) {
                uint32_t item; int pr;
                pop_item(t, item, &pr);
                if (!spawn_wq_thread(k, t, item, pr)) { t.wq_items.push_front({item, pr}); return Ret::fail(ENOMEM); }
            } else if (!(a[3] & kWqOvercommit)) {
                // at the thread limit: the request waits for a returning thread
            }
        }
        if (k.trace) fprintf(stderr, "[wq] %d reqthreads n=%u prio %u (idle %d, threads %d)\n", t.pid, a[2], a[3], t.wq_idle, t.wq_threads);
        return Ret::ok(0);
    }
    if (!t.wq_open) return Ret::fail(EINVAL);
    switch ((int)a[0]) {
    case kQueueAdd: {
        t.wq_items.push_back({a[1], (int)a[3]});
        if (k.trace) fprintf(stderr, "[wq] %d queue_add item 0x%x affinity %d prio %d (idle %d, threads %d)\n", t.pid, a[1], (int)a[2], (int)a[3], t.wq_idle, t.wq_threads);
        // Hand it to an idle thread only if one is left for it: idle threads that were already
        // woken for earlier items have not popped them yet. Otherwise a second item could wait
        // behind a first one that blocks on it (libdispatch: CFMachPort teardown waits on a
        // worker for the low queue for a cancel handler that needs a worker for the default
        // queue; lockdownd and CommCenter deadlocked there).
        if ((int)t.wq_items.size() <= t.wq_idle) { k.ipc.cv.notify_key_one(&t.wq_items); return Ret::ok(0); }
        if (t.wq_threads < kMaxWqThreads) {
            uint32_t item;
            pop_item(t, item);
            if (!spawn_wq_thread(k, t, item)) { t.wq_items.push_front({item, (int)a[3]}); return Ret::fail(ENOMEM); }
        }
        return Ret::ok(0);
    }
    case kQueueRemove: {
        for (auto it = t.wq_items.begin(); it != t.wq_items.end(); ++it)
            if (it->first == a[1]) { t.wq_items.erase(it); return Ret::ok(0); }
        return Ret::fail(ESRCH);
    }
    case kThreadReturn:
    case kThreadKeventReturn:
    case kThreadWorkloopReturn: {
        if (!me.wq) return Ret::fail(EINVAL);
        me.sigmask = kWqSigMask;   // reset to the default workqueue thread mask
        if (me.wq_cur_kqfd >= 0) {
            int done_kq = me.wq_cur_kqfd;
            me.wq_cur_kqfd = -1;
            lk.unlock();
            if ((a[0] == kThreadKeventReturn || a[0] == kThreadWorkloopReturn) && a[1] && a[2])
                kq_apply_workq_changes(k, done_kq, a[1], a[2]);
            kq_servicer_done(done_kq);
            lk.lock();
        }
        uint32_t item = 0; int prio = 0;
        int kev_kqfd = -1;
        uint64_t kev_kqid = 0;
        std::vector<uint8_t> kev_batch;
#ifdef IOS_USER_COOPERATIVE
        if (!me.restart.has(sched::RestartState::kCounted)) { t.wq_idle++; me.restart.count([](void* o) { ((Task*)o)->wq_idle--; }, &t); }
#else
        t.wq_idle++;
#endif
        // On 64-bit iOS 13, retiring a wq thread directly in the kernel unmaps its pthread_t without
        // unlinking it from libsystem_pthread's __pthread_head, causing "pthread_t was corrupted"
        // when mmap reuses that VA. Keep idle 64-bit wq threads parked for reuse instead.
        auto idle_until = std::chrono::steady_clock::now() + std::chrono::seconds((t.mem && t.mem->is64) ? 3600 : kReducePoolSecs);
#ifdef IOS_USER_COOPERATIVE
        idle_until = coop::deadline_once(me, idle_until);
#endif
        bool got = false, got_kev = false;
        for (;;) {
            if (!t.wq_kevents.empty()) {
                kev_kqfd = t.wq_kevents.front().kqfd;
                kev_kqid = t.wq_kevents.front().kq_id;
                kev_batch = std::move(t.wq_kevents.front().raw);
                t.wq_kevents.pop_front();
                got_kev = true;
                break;
            }
            if (pop_item(t, item, &prio)) { got = true; break; }
            if (t.exiting) break;
            if (k.ipc.cv.wait_key_until(lk, &t.wq_items, idle_until, ipc::WaitPoint::WorkqPark) == std::cv_status::timeout && t.wq_items.empty() && t.wq_kevents.empty()) break;
#ifdef IOS_USER_COOPERATIVE
            if (k.ipc.cv.parked()) return Ret::fail(EINTR);   // cooperative: restart, still counted
#endif
        }
#ifdef IOS_USER_COOPERATIVE
        me.restart.undo = nullptr;   // uncounted here, not again by finish()
#endif
        t.wq_idle--;
        if (!got && !got_kev) {
            // Idle too long (or exiting): the thread goes away.
            t.wq_threads--;
            if (k.trace) fprintf(stderr, "[wq] %d tid %llu retires\n", t.pid, (unsigned long long)me.tid);
            lk.unlock();
            me.terminate = true;
            k.cpu().halt();
            return Ret::none();
        }
        if (got_kev) me.wq_cur_kqfd = kev_kqfd;
        lk.unlock();
        if (got_kev) {
            enter_kevents(k.cpu(), t, me, t.wqthread, kev_kqid, kev_batch, 1);
            return Ret::none();
        }
        if (k.trace) fprintf(stderr, "[wq] %d tid %llu reused for item 0x%x\n", t.pid, (unsigned long long)me.tid, item);
        enter_item(k.cpu(), me, t.wqthread, item, 1, prio);
        return Ret::none();
    }
    case kSetConc:
        return Ret::ok(0);
    default:
        fprintf(stderr, "[wq] %d workq_kernreturn: unknown op %u\n", t.pid, a[0]);
        return Ret::fail(EINVAL);
    }
}

}  // namespace

void workq_dispatch_kevents(Kernel& k, Task& t, int kqfd, uint64_t kq_id, const uint8_t* raw_events, uint32_t count) {
    if (!count || !t.wqthread || t.exiting) return;
    std::vector<uint8_t> batch(raw_events, raw_events + (size_t)count * 72);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    if (t.exiting || !t.wqthread) return;
    t.wq_kevents.push_back({kqfd, kq_id, std::move(batch)});
    if ((int)(t.wq_items.size() + t.wq_kevents.size()) <= t.wq_idle) {
        k.ipc.cv.notify_key_one(&t.wq_items);
        return;
    }
    if (t.wq_threads < kMaxWqThreads) {
        auto b = std::move(t.wq_kevents.front());
        t.wq_kevents.pop_front();
        if (!spawn_wq_kevent_thread(k, t, b.kqfd, b.kq_id, std::move(b.raw)))
            t.wq_kevents.push_front(std::move(b));
    }
}

void register_bsd_workq(SyscallTable& t) {
    t.bsd[367] = sys_workq_open;
    t.bsd[368] = sys_workq_kernreturn;
}

}  // namespace kern
