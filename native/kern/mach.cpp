// Mach traps and the kernel MIG server for task / thread / host / clock ports
// (mach_port_*, task_*, mach_vm_*, host_*, semaphore_create, thread_*).
#include "kern/host_time.h"
#include <sys/time.h>

#include <cstdio>
#include <cstring>
#include <ctime>
#include <thread>
#ifdef __APPLE__
#include <pthread.h>
// Host Mach traps (<mach/mach_traps.h>, not included: its macros clash with kern/ipc names). R5b.
extern "C" int swtch_pri(int pri);
extern "C" int swtch(void);
extern "C" int thread_switch(unsigned int thread_name, int option, unsigned int option_time);
#endif

#include "kern/ipc/mig.h"
#include "kern/iokit/user_client.h"
#include "kern/qos.h"
#include "kern/kernel.h"
#include "kern/abi64.h"
#include "profile/profile.h"
#include "kern/sync.h"
#include "kern/host_vm.h"
#include "host/perf.h"
#include "kern/yield.h"
#include "profile/profile.h"

namespace kern {

using namespace ipc;

namespace {

struct TaskObj : KObject {
    Task* t;
    explicit TaskObj(Task* tt) : t(tt) {}
    const char* kind() const override { return "task"; }
    void handle(Kernel& k, Task& s, std::unique_ptr<Message> m) override { k.kernel_mig(s, std::move(m), t, nullptr); }
};
struct ThreadObj : KObject {
    Thread* th;
    explicit ThreadObj(Thread* x) : th(x) {}
    const char* kind() const override { return "thread"; }
    void handle(Kernel& k, Task& s, std::unique_ptr<Message> m) override { k.kernel_mig(s, std::move(m), th->task, th); }
};
struct HostObj : KObject {
    bool priv;
    explicit HostObj(bool p) : priv(p) {}
    const char* kind() const override { return priv ? "host_priv" : "host"; }
    void handle(Kernel& k, Task& s, std::unique_ptr<Message> m) override { k.kernel_mig(s, std::move(m), nullptr, nullptr); }
};

// A memory entry (mach_make_memory_entry): a host alias of the source pages, so mach_vm_map
// of the entry in any task shares them (CA shmem, IOSurface-less shared buffers). Host-page
// (16K) granular: `delta` is the offset of the requested start inside the first host page.
struct MemEntryObj : KObject {
    void* host = nullptr;
    size_t hlen = 0;
    uint32_t delta = 0, size = 0;
    ~MemEntryObj() override { host_unalias(host, hlen); }
    const char* kind() const override { return "mem_entry"; }
    void handle(Kernel& k, Task&, std::unique_ptr<Message> m) override {
        auto rep = Reply::error(*m, MIG_BAD_ID);
        if (rep->dest) k.ipc.deliver(std::move(rep));
        k.ipc.destroy_message(std::move(m));
    }
};

// One region: consecutive mapped guest pages with the same protection, the whole run even
// when addr is inside it (xnu returns the entry start). The caller holds g.mu.
struct Region { uint64_t start = 0, end = 0; uint8_t prot = 0; };
bool find_region(mem::GuestMem& g, uint64_t addr, Region& r) {
    const auto& pt = g.prot_table();
    const uint64_t n = pt.size();
    uint64_t p = addr >> 12;
    while (p < n && !(pt[p] & mem::Mapped)) p++;
    if (p >= n) return false;
    uint64_t s = p, e = p + 1;
    while (s > 0 && pt[s - 1] == pt[p]) s--;
    while (e < n && pt[e] == pt[p]) e++;
    r.start = s << 12; r.end = e << 12; r.prot = pt[p] & 7;
    return true;
}

// Words of the vm_region info for `flavor` (ARM layouts, pack(4)). Returns the word count, or 0
// for an unknown flavor or a short `cnt`. VM_REGION_BASIC_INFO_64 (9) has a u64 offset,
// BASIC_INFO (10) a u32 one; there are no memory objects here, so everything else is zero.
uint32_t region_info(uint32_t flavor, uint32_t cnt, const Region& r, uint32_t* w) {
    const uint32_t pages = (uint32_t)((r.end - r.start) >> 12);
    uint32_t n = 0;
    switch (flavor) {
    case 9: n = 9; break;
    case 10: n = 8; break;
    case 11: n = 8; break;    // VM_REGION_EXTENDED_INFO
    case 12: n = 5; break;    // VM_REGION_TOP_INFO
    default: return 0;
    }
    if (cnt < n) return 0;
    memset(w, 0, n * 4);
    if (flavor == 9 || flavor == 10) { w[0] = r.prot; w[1] = 7; w[2] = 1; }   // inherit VM_INHERIT_DEFAULT
    else if (flavor == 11) { w[0] = r.prot; w[2] = pages; w[5] = pages; w[6] = 1; w[7] = 2u << 24; }   // SM_PRIVATE
    else { w[0] = (uint32_t)(r.start >> 12) | 1; w[1] = 1; w[2] = pages; w[4] = 2; }
    return n;
}

// vm_region_recurse info: 0 = vm_region_submap_info (15 words), 1 = _64 (16), 2 = short _64 (12).
// No submaps, so is_submap and the depth are always 0.
uint32_t submap_info(int kind, const Region& r, uint32_t* w) {
    const uint32_t pages = (uint32_t)((r.end - r.start) >> 12), share = 2u << 24;   // SM_PRIVATE
    const uint32_t n = kind == 0 ? 15 : kind == 1 ? 16 : 12;
    memset(w, 0, n * 4);
    w[0] = r.prot; w[1] = 7; w[2] = 1;
    uint32_t i = kind == 0 ? 4 : 5;   // after the offset (1 or 2 words)
    w[i++] = 0;                       // user_tag
    if (kind != 2) { w[i++] = pages; w[i++] = 0; w[i++] = 0; w[i++] = pages; }   // resident, shared_now_private, swapped, dirtied
    w[i++] = 1;                       // ref_count
    w[i++] = share;                   // shadow_depth, external_pager, share_mode
    return n;
}

// True when every page of [trunc(start), round(start+size)) is mapped (size 0: true).
bool range_mapped(Task& tt, uint64_t start, uint64_t size) {
    if (!size) return true;
    const uint64_t s = start & ~(uint64_t)mem::kPageMask, e = (start + size + mem::kPageMask) & ~(uint64_t)mem::kPageMask;
    if (e > 0x100000000ull) return false;
    std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
    const auto& pt = tt.mem->prot_table();
    for (uint64_t a = s; a < e; a += mem::kPageSize)
        if (!(pt[a >> 12] & mem::Mapped)) return false;
    return true;
}

// mach_vm_protect / vm_protect (xnu vm_user.c + vm_map_protect): [start, start+size) must be
// fully mapped. Guest max_protection is always rwx (GuestMem keeps no max), so set_maximum only
// clears bits from the current protection.
int32_t vm_protect_range(Task& tt, uint64_t start, uint64_t size, bool set_max, uint32_t prot) {
    if (start + size < start || (prot & ~0x17u)) return KERN_INVALID_ARGUMENT;
    if (!size) return KERN_SUCCESS;
    const uint64_t s = start & ~(uint64_t)mem::kPageMask, e = (start + size + mem::kPageMask) & ~(uint64_t)mem::kPageMask;
    if (e > 0x100000000ull) return KERN_INVALID_ADDRESS;
    std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
    if (!range_mapped(tt, start, size)) return KERN_INVALID_ADDRESS;
    const auto& pt = tt.mem->prot_table();
    prot &= 7;
    if (!set_max) { tt.mem->protect((uint32_t)s, (uint32_t)(e - s), (uint8_t)prot); return KERN_SUCCESS; }
    for (uint64_t a = s; a < e;) {   // runs of equal current protection
        uint8_t cur = pt[a >> 12] & 7;
        uint64_t b = a + mem::kPageSize;
        while (b < e && (pt[b >> 12] & 7) == cur) b += mem::kPageSize;
        tt.mem->protect((uint32_t)a, (uint32_t)(b - a), (uint8_t)(cur & prot));
        a = b;
    }
    return KERN_SUCCESS;
}

// mach_port_* helpers (xnu ipc_port_translate_receive): the entry for a receive right, or null
// with `kr` = INVALID_RIGHT (NULL/DEAD name, or not a receive right) / INVALID_NAME (absent).
inline bool name_valid(uint32_t n) { return n != NAME_NULL && n != NAME_DEAD; }
Entry* translate_receive(Task& t, uint32_t name, int32_t& kr) {
    kr = KERN_INVALID_RIGHT;
    if (!name_valid(name)) return nullptr;
    Entry* e = t.space.find(name);
    if (!e) { kr = KERN_INVALID_NAME; return nullptr; }
    if (!(e->type & TYPE_RECEIVE) || !e->port) return nullptr;
    kr = KERN_SUCCESS;
    return e;
}

// host_get/set_special_port storage (realhost.special[]): ids 8..20 hold send rights.
Right* host_special() { static Right* a = new Right[21]; return a; }

// Fake host statistics, scaled from the profile's memory (4 KB pages).
struct VmStats { uint32_t free, active, inactive, wire; };
VmStats vm_stats() {
    uint64_t total = (uint64_t)profile::physmem_mb() << 8;
    return {(uint32_t)(total * 44 / 100), (uint32_t)(total * 24 / 100), (uint32_t)(total * 14 / 100), (uint32_t)(total * 17 / 100)};
}
void cpu_ticks(uint32_t t[4]) {   // user, system, idle, nice (100 Hz, from the wall clock)
    uint64_t s = (uint64_t)time(nullptr) * 100;
    t[0] = (uint32_t)(s / 10); t[1] = (uint32_t)(s / 20); t[2] = (uint32_t)(s - s / 10 - s / 20); t[3] = 0;
}

// A send right made from a kernel-held port (like ipc_port_make_send).
Right send_right(const PortRef& p) {
    if (!p || p->dead) return Right{};
    p->srights++;
    return Right{p, PORT_SEND};
}
uint32_t give_send(Kernel& k, Task& t, const PortRef& p) { return k.ipc.insert(t, send_right(p)); }

// vm_allocate / vm_map fixed without VM_FLAGS_OVERWRITE: fail on an occupied range, else map
// fresh zero pages. The check and the map are one step under the page-table lock; with a
// separate check, another thread's anywhere allocation could land in the range in between
// and be overwritten. The Jits are invalidated after the lock is dropped, as do_mmap does.
uint32_t map_fixed_if_free(Kernel& k, Task& tt, uint32_t addr, uint32_t size, int& err) {
    uint32_t where = addr & ~mem::kPageMask;
    uint32_t len = ((addr + size + mem::kPageMask) & ~mem::kPageMask) - where;
    {
        std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
        if (!size || !tt.mem->range_free(where, len)) { err = 1; return 0; }
        tt.mem->map(where, len, 3);
    }
    err = 0;
    k.invalidate(tt, where, len, Kernel::Inval::VmAlloc);
    return where;
}

}  // namespace

std::shared_ptr<KObject> make_host_kobject(Kernel&, bool priv) { return std::make_shared<HostObj>(priv); }
std::shared_ptr<KObject> make_task_kobject(Kernel&, Task* t) { return std::make_shared<TaskObj>(t); }
std::shared_ptr<KObject> make_thread_kobject(Kernel&, Thread* t) { return std::make_shared<ThreadObj>(t); }

Thread* Kernel::thread_from_port(Task& t, uint32_t name) {
    Entry* e = t.space.find(name);
    ThreadObj* o = (e && e->port) ? dynamic_cast<ThreadObj*>(e->port->kobj.get()) : nullptr;
    return o ? o->th : nullptr;
}

// Sleeps until `d`, cut short only by task exit or kick. Returns KERN_SUCCESS or KERN_ABORTED.
// Ipc::mu held through `lk`.
static int32_t trap_sleep_until(Kernel& k, std::unique_lock<std::mutex>& lk, std::chrono::steady_clock::time_point d) {
    using Clock = std::chrono::steady_clock;
#ifdef IOS_USER_COOPERATIVE
    d = coop::deadline_once(k.thread(), d);
#endif
    Task& t = k.task();
    while (!t.exiting && !k.thread().kicked && Clock::now() < d) {
        k.ipc.cv.wait_key_until(lk, &k.thread(), d, ipc::WaitPoint::SemwaitSignal);
        if (k.ipc.cv.parked()) return KERN_ABORTED;   // cooperative: restart
    }
    return (t.exiting || k.thread().kicked) ? KERN_ABORTED : KERN_SUCCESS;
}

namespace yield {
bool enabled() {
    static const bool on = [] { const char* e = getenv("IOSUSER_YIELD_PARK"); return !e || atoi(e) != 0; }();
    return on;
}
}  // namespace yield

void Kernel::mach_trap(int num) {
    cpu::Cpu& c = cpu();
    uint32_t r0 = c.reg(0);
    int32_t ret = KERN_SUCCESS;
    if (trace) {
        static thread_local unsigned fast = 0;
        if ((num == -3 || num == -59 || num == -61) && (++fast == 5000 || fast == 500000))
            fprintf(stderr, "[mach] t%llu %u fast traps (last %d) pc=0x%08x lr=0x%08x\n", (unsigned long long)thread().tid, fast, num, c.reg(15), c.reg(14));
    }
    if (num == -3) {  // mach_absolute_time -> r0:r1
        uint64_t t = mach_absolute_time();
        if (c.is64()) { c.set_xreg(0, t); return; }   // A64: the whole u64 in x0
        c.set_reg(0, (uint32_t)t);
        c.set_reg(1, (uint32_t)(t >> 32));
        return;
    }
    if (num == -59 || num == -60 || num == -61) {  // swtch_pri, swtch, thread_switch
        static thread_local unsigned spins = 0;
        ++spins;
        if ((trace && spins == 1000) || spins == 1000000)  // a million yields: almost surely a livelock
            fprintf(stderr, "[mach] t%llu %u yields (spin?) pc=0x%08x lr=0x%08x r0=0x%x\n", (unsigned long long)thread().tid, spins, c.reg(15), c.reg(14), r0);
        if (spins == 1000000) {  // frame-pointer chain (r7) for the livelock report
            uint32_t fp = c.reg(7);
            for (int i = 0; i < 14 && fp; i++) {
                uint32_t fr[2] = {};
                if (!task().mem->read(fp, fr, 8)) break;
                fprintf(stderr, "[mach]   bt%d lr=0x%08x\n", i, fr[1]);
                if (fr[0] <= fp) break;
                fp = fr[0];
            }
        }
#ifdef IOS_USER_COOPERATIVE
        c.halt(); thread().yield_req = true;   // S6: run_slice returns Yield
#else
        // As on the device (kern/yield.h): with ncpu other guest threads runnable, the yielder blocks until
        // they block or its quantum (10 ms) ends; thread_switch DEPRESS for its time. SWITCH_OPTION_WAIT keeps
        // the timed wait below.
        if (yield::enabled() && yield::others() >= (int)profile::ncpu() && (num != -61 || c.reg(1) <= 1)) {
            uint32_t us = 10000;
            if (num == -61 && c.reg(1) == 1 && c.reg(2)) us = std::min<uint32_t>(c.reg(2), 1000) * 1000u;
            Thread& th = thread();
            Task& tk = task();
            bool o = yield::park((int)profile::ncpu(), std::chrono::microseconds(us),
                                 [&] { return tk.exiting || th.kicked.load(std::memory_order_relaxed); });
            c.set_reg(0, num == -61 ? (uint32_t)KERN_SUCCESS : (o ? 1u : 0u));
            return;
        }
#ifdef __APPLE__
        // R5b (PURPLISH_QOS_SWITCH): the host's own traps, as xnu syscall_subr.c: swtch_pri depresses and
        // blocks only when others are runnable and returns whether they are; thread_switch(name, option, ms)
        // hands off to the hinted thread, DEPRESS = lowest priority until this thread runs again (at most
        // ms), so a spinner at a high class lets a lock holder at a lower class run; WAIT = a real timed wait.
        if (qos::switch_on()) {
            int32_t res = 0;
            if (num == -59) res = ::swtch_pri(0) ? 1 : 0;
            else if (num == -60) res = ::swtch() ? 1 : 0;
            else {
                uint32_t opt = c.reg(1), ms = c.reg(2);
                if (opt > 2) res = KERN_INVALID_ARGUMENT;
                else {
                    unsigned int hint = 0;   // MACH_PORT_NULL
                    if (r0) {   // hint: the guest thread's host thread (try only: never wait for the lock in a spin loop)
                        std::unique_lock<std::mutex> lk(ipc.mu, std::try_to_lock);
                        if (lk.owns_lock()) {
                            Thread* th = thread_from_port(task(), r0);
                            if (th && th != &thread() && !th->done && th->hthread) hint = pthread_mach_thread_np(th->hthread);
                        }
                    }
                    if (opt == 2) {   // SWITCH_OPTION_WAIT: hand off, then sleep ms (cut short by exit / kick, as THREAD_ABORTSAFE)
                        if (hint) ::thread_switch(hint, 0, 0);   // SWITCH_OPTION_NONE
                        if (ms) {
                            std::unique_lock<std::mutex> lk(ipc.mu);
                            trap_sleep_until(*this, lk, std::chrono::steady_clock::now() + std::chrono::milliseconds(ms));
                        }
                    } else {
                        ::thread_switch(hint, (int)opt, opt == 1 ? (ms ? ms : 1) : 0);   // SWITCH_OPTION_NONE 0 / DEPRESS 1
                    }
                }
            }
            c.set_reg(0, (uint32_t)res);
            return;
        }
#endif
        std::this_thread::yield();
#endif
        c.set_reg(0, 0);
        return;
    }
    std::unique_lock<std::mutex> lk(ipc.mu);
    Task& t = task();
    switch (num) {
    case -26: {  // mach_reply_port
        uint32_t name = 0;
        ipc.allocate(t, RIGHT_RECEIVE, name);
        t.space.find(name)->port->label = "reply";
        ret = (int32_t)name;
        break;
    }
    case -27: ret = (int32_t)give_send(*this, t, thread().port); break;
    case -28: ret = (int32_t)give_send(*this, t, t.self); break;
    case -29: ret = (int32_t)give_send(*this, t, host_port); break;
    case -32:    // mach_msg_overwrite_trap (iOS 6): receive buffer = r8 (0 = same as the send buffer)
    case -31: {
        // mach_msg_trap(msg, option, send_size, rcv_size, rcv_name, timeout, notify)
        uint32_t option = c.reg(1);
        ret = KERN_SUCCESS;
#ifdef IOS_USER_COOPERATIVE
        if ((option & 1) && thread().restart.has(sched::RestartState::kSendDone)) option &= ~1u;   // S10: sent before the park
#endif
        if (option & 1) ret = ipc.send(t, r0, option, c.reg(2), c.reg(5), &lk);
#ifdef IOS_USER_COOPERATIVE
        if ((option & 1) && ret == KERN_SUCCESS) thread().restart.set(sched::RestartState::kSendDone);
#endif
        if (trace && (option & 2)) fprintf(stderr, "[mach] t%llu mach_msg receive on 0x%x (timeout %s%u)\n", (unsigned long long)thread().tid, c.reg(4), (option & 0x100) ? "" : "none/", c.reg(5));
        uint32_t rcvbuf = (num == -32 && c.reg(8)) ? c.reg(8) : r0;
        if (num == -32 && trace) fprintf(stderr, "[mach] overwrite msg 0x%x opt 0x%x r8 0x%x\n", r0, option, c.reg(8));
        if (ret == KERN_SUCCESS && (option & 2)) ret = ipc.receive(t, rcvbuf, option, c.reg(3), c.reg(4), c.reg(5), lk);
        if (trace && ret) fprintf(stderr, "[mach] t%llu mach_msg opt 0x%x -> 0x%x\n", (unsigned long long)thread().tid, option, ret);

        break;
    }
    case -33: case -34: case -35: case -36: case -37: case -38: case -39:
        ret = sem_trap(*this, num, lk);
        break;
    case -44:    // task_name_for_pid(target, pid, *name)
    case -45: {  // task_for_pid(target, pid, *task)
        // Any live task (everything runs as root here).
        Task* target = (c.reg(1) == 0) ? &t : find_task((int)c.reg(1));
        if (target && !target->zombie && target->self) { mem().w32(c.reg(2), give_send(*this, t, target->self)); ret = 0; }
        else ret = KERN_FAILURE;
        break;
    }
    case -100: {  // iokit_user_client_trap(connect, index, p1..p6) (IOConnectTrap0-6)
        Entry* e = t.space.find(r0);
        uint32_t a[6] = {c.reg(2), c.reg(3), c.reg(4), c.reg(5), c.reg(6), c.reg(8)};
        ret = iokit::connect_trap(e && e->port ? e->port->kobj.get() : nullptr, c.reg(1), a);
        if (ret == (int)0xe00002c7 || ret == (int)0xe00002c2) {   // no trap there (only AMC streams have one): as before
            fprintf(stderr, "[mach] UNIMPLEMENTED trap -100 iokit_user_client_trap(0x%x, 0x%x, 0x%x) lr=0x%08x -> KERN_FAILURE\n", r0,
                    c.reg(1), c.reg(2), c.reg(14));
            ret = KERN_FAILURE;
        }
        break;
    }
    case -46: {  // pid_for_task(task, *pid)
        Entry* e = t.space.find(r0);
        TaskObj* to = (e && e->port) ? dynamic_cast<TaskObj*>(e->port->kobj.get()) : nullptr;
        if (to) { mem().w32(c.reg(1), (uint32_t)to->t->pid); ret = 0; }
        else ret = KERN_FAILURE;
        break;
    }
    case -89: {  // mach_timebase_info_trap(info*)
        kern::HostTimebase tb;
        mach_timebase_info(&tb);
        uint32_t v[2] = {tb.numer, tb.denom};
        mem().write(r0, v, 8);
        break;
    }
    case -90: {  // mach_wait_until_trap(u64 deadline, in mach absolute time)
        uint64_t dl = c.is64() ? c.xreg(0) : ((uint64_t)r0 | ((uint64_t)c.reg(1) << 32)), now = mach_absolute_time();
        if (dl <= now) break;
        kern::HostTimebase tb;
        mach_timebase_info(&tb);
        uint64_t ns = (dl - now) * tb.numer / tb.denom;
        ret = trap_sleep_until(*this, lk, std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns));
        break;
    }
    case -62: {  // clock_sleep_trap(clock, sleep_type, sec, nsec, mach_timespec* wakeup)
        uint32_t type = c.reg(1);
        int64_t ns = (int64_t)(int32_t)c.reg(2) * 1000000000 + (int32_t)c.reg(3);
        if (type == 0) {  // TIME_ABSOLUTE: the clock's own time (wall clock, as clock_get_time reports)
            struct timeval tv;
            gettimeofday(&tv, nullptr);
            ns -= (int64_t)tv.tv_sec * 1000000000 + (int64_t)tv.tv_usec * 1000;
        } else if (type != 1) { ret = 4; break; }  // KERN_INVALID_VALUE (TIME_RELATIVE = 1)
        if (ns > 0) ret = trap_sleep_until(*this, lk, std::chrono::steady_clock::now() + std::chrono::nanoseconds(ns));
        if (ret == KERN_SUCCESS && c.reg(4)) {
            struct timeval tv;
            gettimeofday(&tv, nullptr);
            uint32_t ts[2] = {(uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec * 1000};
            mem().write(c.reg(4), ts, 8);
        }
        break;
    }
    case -91: ret = (int32_t)timers->create(t); break;                                                    // mk_timer_create
    case -92: ret = ipc.mod_refs(t, r0, RIGHT_RECEIVE, -1); break;                                          // mk_timer_destroy
    case -93: ret = timers->arm(t, r0, c.is64() ? c.xreg(1) : ((uint64_t)c.reg(1) | ((uint64_t)c.reg(2) << 32))); break;   // mk_timer_arm(name, u64; A64: in x1)
    case -94: ret = timers->cancel(t, r0, c.reg(1)); break;                                                 // mk_timer_cancel(name, *u64)
    case -95: ret = timers->arm(t, r0, c.is64() ? c.xreg(2) : ((uint64_t)c.reg(3) | ((uint64_t)c.reg(4) << 32))); break;   // mk_timer_arm_leeway(name, flags, expire_time, leeway)
    case -70: {  // host_create_mach_voucher_trap(host, recipes, recipes_size, voucher_out) (iOS 13 libdispatch)
        PortRef vp = ipc.new_port("voucher");
        uint32_t name = ipc.insert(t, send_right(vp));
        uint32_t outp = c.reg(3);
        ret = (outp && mem().write(outp, &name, 4)) ? 0 : KERN_INVALID_ADDRESS;
        break;
    }
    case -72: {  // mach_voucher_extract_attr_recipe_trap(voucher, key, recipe, recipe_size_inout)
        uint32_t zero = 0, outp = c.reg(3);
        if (outp) mem().write(outp, &zero, 4);
        ret = 0;
        break;
    }
    case -50: {  // thread_get_special_reply_port (iOS 13 libdispatch)
        PortRef p = ipc.new_port("special_reply");
        ret = (int32_t)ipc.insert(t, Right{p, PORT_RECEIVE});
        break;
    }
    case -43: {   // mach_generate_activity_id(target, count, uint64_t *activity_id)
        static std::atomic<uint64_t> next_act{1};
        uint32_t count = c.reg(1);
        uint32_t out_p = c.reg(2);
        if (!count || !out_p) { ret = KERN_INVALID_ARGUMENT; break; }
        uint64_t id = next_act.fetch_add(count);
        ret = mem().write(out_p, &id, 8) ? KERN_SUCCESS : KERN_INVALID_ADDRESS;
        break;
    }
    case -10: case -12: case -14: case -16: case -17: case -18: case -19: case -20: case -21: case -22: case -23:
    case -15: case -24: case -25: case -40: case -41: case -42: case -11: case -13: case -76: case -77:
        // iOS 6 _kernelrpc_mach_vm_* / mach_port_* traps: libsystem_kernel falls back to the MIG call
        // on MACH_SEND_INVALID_DEST (the 8C148 libSystem never issues these). iOS 7 (xnu-2423) adds
        // vm_map (-15), port_construct/destruct (-24/-25), port_guard/unguard (-41/-42), same fallback.
        // iOS 5 (xnu-1878, 9A334 mach_trap_table) also has the 32-bit _kernelrpc_vm_allocate/deallocate/protect
        // traps at -11/-13/-15 (kern_invalid in 2050/2107).
        ret = (int32_t)0x10000003;
        break;
    default: {
        auto it = table.trap_names.find(num);
        fprintf(stderr, "[mach] UNIMPLEMENTED trap %d %s(0x%x, 0x%x, 0x%x) lr=0x%08x -> KERN_FAILURE\n", num,
                it == table.trap_names.end() ? "?" : it->second, r0, c.reg(1), c.reg(2), c.reg(14));
        ret = KERN_FAILURE;
    }
    }
    if (trace && num != -31 && num != -32) fprintf(stderr, "[mach] t%llu trap %d = 0x%x\n", (unsigned long long)thread().tid, num, ret);
    c.set_reg(0, (uint32_t)ret);
}

// --- mach_port_* helpers ---

static uint32_t type_of(const Entry& e) {
    uint32_t t = e.type;
    if (e.dnrequest) t |= TYPE_DNREQUEST;
    return t;
}

// Installs `r` under a caller-chosen name (mach_port_insert_right).
static int32_t insert_at(Kernel& k, Task& t, uint32_t name, Right r) {
    Space& s = t.space;
    if (!r.port) return KERN_INVALID_CAPABILITY;
    Port* p = r.port.get();
    Entry* e = s.find(name);
    if (e) {
        if (e->port.get() != p) { k.ipc.release(r); return KERN_NAME_EXISTS; }
        if (r.type == PORT_SEND) {
            if (e->type & TYPE_SEND) { e->urefs++; p->srights--; }
            else { e->type |= TYPE_SEND; e->urefs = 1; }
        } else if (r.type == PORT_RECEIVE) {
            e->type |= TYPE_RECEIVE; p->receiver = &t;
        } else {
            k.ipc.release(r);
            return KERN_RIGHT_EXISTS_COMPAT;
        }
        return KERN_SUCCESS;
    }
    if (r.type != PORT_SEND_ONCE && s.rev.count(p)) { k.ipc.release(r); return KERN_RIGHT_EXISTS_COMPAT; }
    Entry ne;
    ne.port = r.port;
    if (r.type == PORT_SEND) { ne.type = TYPE_SEND; ne.urefs = 1; s.rev[p] = name; }
    else if (r.type == PORT_RECEIVE) { ne.type = TYPE_RECEIVE; p->receiver = &t; s.rev[p] = name; }
    else ne.type = TYPE_SEND_ONCE;
    s.names[name] = std::move(ne);
    return KERN_SUCCESS;
}

#ifdef IOSUSER_SOFTMEM
// share_range moves pool frames of `src` into a host region and frees them. A thread of src storing into
// one of those frames right then (its page-table entry read just before) writes into a freed frame that
// the pool may already have handed to someone else (a new thread's stack), and the store is lost:
// Cydia hung in @synchronized behind a lock its worker had released, or crashed on a bad frame pointer,
// while backboardd remapped its CoreAnimation memory (whole 16K host pages, neighbours included).
// Park src's other threads first, as fork does. Called with ipc.mu held (kernel_mig).
static uint8_t* share_range_quiesced(Kernel& k, Task& src, uint32_t addr, uint32_t len) {
    std::unique_lock<std::mutex> lk(k.ipc.mu, std::adopt_lock);
    k.fork_quiesce(src, true, lk);
    uint8_t* p = src.mem ? src.mem->share_range(addr, len) : nullptr;
    k.fork_quiesce(src, false, lk);
    lk.release();
    return p;
}
#endif

void Kernel::kernel_mig(Task& sender, std::unique_ptr<Message> mp, Task* target, Thread* target_thread) {
    Message& m = *mp;
    Req q(m);
    Task& tt = target ? *target : sender;
    perf::set_call_key(perf::kKeyMig | ((uint32_t)m.id & 0xffffffu));   // the mach_msg in progress is this routine
    if (trace) fprintf(stderr, "[mig] t%llu id %d %s to %s\n", (unsigned long long)thread().tid, m.id, mig_name(m.id), m.dest.port->label.c_str());
    std::unique_ptr<Message> rep;
    auto simple = [&](int32_t kr) { rep = Reply::error(m, kr); };

    if (tt.zombie || !tt.mem) {
        simple(KERN_INVALID_TASK);
        if (rep && rep->dest) ipc.deliver(std::move(rep));
        ipc.destroy_message(std::move(mp));
        return;
    }
    // iOS 6 libsystem_kernel sends the 64-bit mach_vm_* forms (mach_vm_address_t / mach_vm_size_t as
    // two words each) where iOS 4 sent 32-bit ones; those get their own handlers (id + 100000).
    int mid = m.id;
    // 4811 (map), 4813 (remap), 4817 (make_memory_entry) pick the layout themselves.
    if (profile::mig64() &&
        (mid <= 4810 ? mid >= 4800 : (mid == 4815 || mid == 4816 || mid == 4818)))
        mid += 100000;
    switch (mid) {
    case 104800: {  // mach_vm_allocate(inout u64 address, u64 size, flags) -> u64 address
        uint32_t addr = q.arg(0), size = q.arg(2), flags = q.arg(4);
        int err = 0;
        uint32_t where = 0;
        // xnu-2050 vm_user.c mach_vm_allocate: size 0 succeeds with address 0; ANYWHERE ignores the
        // passed address (callers leave junk there, e.g. 1); a fixed address is page-truncated.
        if (flags & 1) addr = 0; else addr &= ~0xfffu;
        if (size == 0) {}
        else if (!(flags & 1) && addr == 0) err = 1;
        else if (!(flags & 1) && !(flags & 0x4000)) where = map_fixed_if_free(*this, tt, addr, size, err);
        else where = do_mmap(tt, addr, size, 3, (flags & 1) ? 0x1002 : 0x1012, -1, 0, err);
        Reply r(m); r.ndr(); r.u32(err ? KERN_NO_SPACE : 0); r.u64(abi64::out(*tt.mem, where));
        rep = r.build();
        if (trace) fprintf(stderr, "[mig]   mach_vm_allocate64(0x%x, 0x%x, flags %u) = 0x%x\n", addr, size, flags, where);
        break;
    }
    case 104801: {  // mach_vm_deallocate(u64 address, u64 size)
        uint32_t addr = q.arg(0), size = q.arg(2);
        if (size) { check_stack_unmap(tt, addr, size, "vm_deallocate"); tt.mem->unmap(addr, size); invalidate(tt, addr, size, Inval::VmDealloc); }
        simple(0);
        break;
    }
    case 104802:  // mach_vm_protect(u64 address, u64 size, set_maximum, new_protection)
        simple(vm_protect_range(tt, abi64::win(q.arg64(0)), q.arg64(2), q.arg(4) != 0, q.arg(5)));
        break;
    case 104803:    // mach_vm_inherit(u64 address, u64 size, new_inheritance)
    case 104809:    // mach_vm_msync(u64 address, u64 size, sync_flags)
    case 104810: {  // mach_vm_behavior_set(u64 address, u64 size, new_behavior)
        uint64_t a = abi64::win(q.arg64(0)), sz = q.arg64(2);
        uint32_t v = q.arg(4);
        if (a + sz < a || (mid == 104803 && v > 3) || (mid == 104810 && v > 6) ||
            (mid == 104809 && (v & 0x11) == 0x11)) { simple(KERN_INVALID_ARGUMENT); break; }   // inherit > LAST_VALID, behavior > CAN_REUSE, ASYNC|SYNC
        simple(range_mapped(tt, a, sz) ? KERN_SUCCESS : KERN_INVALID_ADDRESS);
        break;
    }
    case 3807:      // vm_write(address, data OOL, dataCnt): cynject writes its loader into launchd with it
    case 104806: {  // mach_vm_write(u64 address, data OOL, dataCnt) into the target task
        Desc* d = q.desc(0);
        const bool w = mid == 104806;
        uint64_t a = w ? abi64::win(q.arg64(0)) : q.arg(0);
        uint32_t cnt = w ? q.arg(2) : q.arg(1);
        if (!d || d->ool.size() < cnt) { simple(KERN_INVALID_ARGUMENT); break; }
        bool ok = a + cnt <= 0x100000000ull && tt.mem->write((uint32_t)a, d->ool.data(), cnt);
        if (ok) invalidate(tt, (uint32_t)a, cnt, Inval::VmWrite);
        simple(ok ? KERN_SUCCESS : KERN_INVALID_ADDRESS);
        break;
    }
    // ---- mach_port (target task's space) ----
    case 3200: {  // mach_port_names -> names[], types[]
        std::vector<uint8_t> names, types;
        for (auto& [n, e] : tt.space.names) {
            uint32_t ty = type_of(e);
            names.insert(names.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
            types.insert(types.end(), (uint8_t*)&ty, (uint8_t*)&ty + 4);
        }
        uint32_t cnt = (uint32_t)tt.space.names.size();
        Reply r(m); r.ool(std::move(names)); r.ool(std::move(types)); r.ndr(); r.u32(cnt); r.u32(cnt);
        rep = r.build();
        break;
    }
    case 3201: {  // mach_port_type(name) -> ptype
        uint32_t name = q.arg(0);
        Entry* e = tt.space.find(name);
        Reply r(m); r.ndr();
        if (name == NAME_DEAD) { r.u32(0); r.u32(TYPE_DEAD_NAME); }   // xnu: MACH_PORT_DEAD is a dead name
        else { r.u32(e ? 0 : KERN_INVALID_NAME); r.u32(e ? type_of(*e) : 0); }
        rep = r.build();
        break;
    }
    case 3203:    // mach_port_allocate_name(right, name)
    case 3204: {  // mach_port_allocate(right) -> name
        uint32_t name = 0;
        int32_t kr = ipc.allocate(tt, q.arg(0), name, m.id == 3203 ? q.arg(1) : 0);
        Reply r(m); r.ndr(); r.u32(kr);
        if (m.id == 3204) r.u32(name);
        rep = r.build();
        break;
    }
    case 3205: {  // mach_port_destroy(name)
        Entry* e = tt.space.find(q.arg(0));
        if (e) ipc.drop_entry(tt, q.arg(0));
        simple(e || !name_valid(q.arg(0)) ? KERN_SUCCESS : KERN_INVALID_NAME);   // xnu: NULL / DEAD succeed
        break;
    }
    case 3206: {  // mach_port_deallocate(name)
        uint32_t name = q.arg(0);
        Entry* e = tt.space.find(name);
        int32_t kr;
        if (!e) kr = (name == 0 || name == NAME_DEAD) ? KERN_SUCCESS : KERN_INVALID_NAME;
        else if (e->type & TYPE_SEND_ONCE) kr = ipc.mod_refs(tt, name, RIGHT_SEND_ONCE, -1);
        else if (e->type & TYPE_DEAD_NAME) kr = ipc.mod_refs(tt, name, RIGHT_DEAD_NAME, -1);
        else if (e->type & TYPE_SEND) kr = ipc.mod_refs(tt, name, RIGHT_SEND, -1);
        else kr = KERN_INVALID_RIGHT;
        if (kr && trace) fprintf(stderr, "[mig]   mach_port_deallocate(0x%x) = %d\n", name, kr);
        simple(kr);
        break;
    }
    case 3207: {  // mach_port_get_refs(name, right) -> refs
        Entry* e = tt.space.find(q.arg(0));
        uint32_t right = q.arg(1), refs = 0;
        int32_t kr = e ? 0 : KERN_INVALID_NAME;
        if (e) {
            if (right == RIGHT_SEND) refs = (e->type & TYPE_SEND) ? e->urefs : 0;
            else if (right == RIGHT_RECEIVE) refs = (e->type & TYPE_RECEIVE) ? 1 : 0;
            else if (right == RIGHT_SEND_ONCE) refs = (e->type & TYPE_SEND_ONCE) ? 1 : 0;
            else if (right == RIGHT_PORT_SET) refs = (e->type & TYPE_PORT_SET) ? 1 : 0;
            else if (right == RIGHT_DEAD_NAME) refs = (e->type & TYPE_DEAD_NAME) ? e->urefs : 0;
        }
        Reply r(m); r.ndr(); r.u32(kr); r.u32(refs);
        rep = r.build();
        break;
    }
    case 3208:  // mach_port_mod_refs(name, right, delta)
        simple(ipc.mod_refs(tt, q.arg(0), q.arg(1), (int32_t)q.arg(2)));
        break;
    case 3210: {  // mach_port_set_mscount(name, mscount)
        int32_t kr;
        if (Entry* e = translate_receive(tt, q.arg(0), kr)) e->port->mscount = q.arg(1);
        simple(kr);
        break;
    }
    case 3211: {  // mach_port_get_set_status(name) -> members[]
        Entry* e = tt.space.find(q.arg(0));
        if (!e || !(e->type & TYPE_PORT_SET)) { simple(KERN_INVALID_RIGHT); break; }
        std::vector<uint8_t> v;
        for (Port* p : e->pset->members) {
            auto it = tt.space.rev.find(p);
            uint32_t n = it == tt.space.rev.end() ? 0 : it->second;
            v.insert(v.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
        }
        uint32_t cnt = (uint32_t)e->pset->members.size();
        Reply r(m); r.ool(std::move(v)); r.ndr(); r.u32(cnt);
        rep = r.build();
        break;
    }
    case 3212:    // mach_port_move_member(member, after)
    case 3226:    // mach_port_insert_member(name, pset)
    case 3227: {  // mach_port_extract_member(name, pset)
        Entry* e = tt.space.find(q.arg(0));
        uint32_t setn = q.arg(1);
        Entry* se = setn ? tt.space.find(setn) : nullptr;
        if (!e || !(e->type & TYPE_RECEIVE)) { simple(KERN_INVALID_RIGHT); break; }
        if (setn && (!se || !(se->type & TYPE_PORT_SET))) { simple(KERN_INVALID_RIGHT); break; }
        Port* p = e->port.get();
        // xnu: a port may be in several sets. insert/extract add or drop one membership;
        // move_member leaves every set and joins `after` (0 = none).
        bool in = se && std::find(p->sets.begin(), p->sets.end(), se->pset.get()) != p->sets.end();
        if (trace) fprintf(stderr, "[mig]   %s 0x%x (%s#%llu, in %zu sets) pset 0x%x%s\n", m.id == 3227 ? "extract" : m.id == 3226 ? "insert" : "move",
                           q.arg(0), p->label.c_str(), (unsigned long long)p->serial, p->sets.size(), setn, in ? " (member)" : "");
        if (m.id == 3227) {
            if (!in) { simple(KERN_NOT_IN_SET); break; }
            port_set_leave(p, se->pset.get());
        } else if (m.id == 3226) {
            if (!se) { simple(KERN_INVALID_RIGHT); break; }
            if (in) { simple(KERN_ALREADY_IN_SET_COMPAT); break; }
            port_set_join(p, se->pset.get());
        } else {
            port_set_leave_all(p);
            if (se) port_set_join(p, se->pset.get());
        }
        ipc.cv.notify_key(p);   // a receiver blocked on p sees RCV_PORT_CHANGED
        // Queued messages now reachable through the set: wake its receivers (was a broadcast to every thread).
        if (m.id != 3227 && se && !p->queue.empty()) { ipc.cv.notify_key(se->pset.get()); if (ipc.on_enqueue) ipc.on_enqueue(p); }
        simple(KERN_SUCCESS);
        break;
    }
    case 3213: {  // mach_port_request_notification(name, msgid, sync, notify) -> previous
        uint32_t name = q.arg(0), msgid = q.arg(1), sync = q.arg(2);
        Desc* d = q.desc(0);
        Right notify = d ? std::move(d->right) : Right{};
        Entry* e = tt.space.find(name);
        Right prev;
        int32_t kr = KERN_SUCCESS;
        if (!e) kr = KERN_INVALID_NAME;
        else if (msgid == 72 || msgid == 66) {  // MACH_NOTIFY_DEAD_NAME, MACH_NOTIFY_SEND_POSSIBLE
            // xnu ipc_right_request_alloc: both share the name's one request slot, and a send-possible
            // request also gets the dead-name notification when the port dies. libdispatch's
            // DISPATCH_SOURCE_TYPE_MACH_SEND (DEAD or POSSIBLE) asks for send-possible with sync 0;
            // backboardd's BKPortDeathWatcher watches app task name ports that way (no app-exit
            // events, so SpringBoard thought Setup was still running).
            if (e->type & TYPE_DEAD_NAME) {
                // xnu: fires at once, carrying a user reference on the dead name.
                if (notify) { e->urefs++; ipc.send_dead_name(notify.port, name); notify = Right{}; }
            } else if (!(e->type & (TYPE_SEND | TYPE_RECEIVE | TYPE_SEND_ONCE))) {
                kr = KERN_INVALID_RIGHT;
            } else if (msgid == 66 && sync && notify) {
                // Immediate send-possible: queues here never stay full, so a send is possible now.
                ipc.send_dead_name(notify.port, name, 66);
                notify = Right{};
            } else {
                if (e->dnrequest) prev = Right{std::move(e->dnrequest), PORT_SEND_ONCE};
                e->dnrequest = notify.port;
                notify.port.reset();
            }
        } else if (msgid == 70) {  // MACH_NOTIFY_NO_SENDERS
            if (!(e->type & TYPE_RECEIVE)) kr = KERN_INVALID_RIGHT;
            else {
                Port& p = *e->port;
                if (p.nsrequest) prev = Right{std::move(p.nsrequest), PORT_SEND_ONCE};
                p.nsrequest = notify.port;
                p.nsrequest_sync = sync;
                notify.port.reset();
                if (p.nsrequest && p.srights == 0 && sync <= p.mscount) ipc.notify_no_senders(p);
            }
        } else if (msgid == 69) {  // MACH_NOTIFY_PORT_DESTROYED: receive right only
            if (!(e->type & TYPE_RECEIVE)) kr = KERN_INVALID_RIGHT;
            else {
                Port& p = *e->port;
                if (p.pdrequest) prev = Right{std::move(p.pdrequest), PORT_SEND_ONCE};
                p.pdrequest = notify.port;
                notify.port.reset();
            }
        } else {
            kr = KERN_INVALID_VALUE;
        }
        if (trace) fprintf(stderr, "[mig] request_notification name 0x%x msgid %u sync %u type 0x%x -> kr %d%s%s\n", name, msgid, sync,
                           e ? e->type : 0, kr, notify ? " (notify right dropped)" : "", prev.port ? " (prev returned)" : "");
        if (notify) ipc.release(notify);
        if (kr) { ipc.release(prev); simple(kr); break; }
        // `previous` is always a send-once right (MIG checks MOVE_SEND_ONCE even when it is null).
        prev.type = PORT_SEND_ONCE;
        Reply r(m); r.port(std::move(prev));
        rep = r.build();
        break;
    }
    case 3214: {  // mach_port_insert_right(name, poly)
        Desc* d = q.desc(0);
        Right r = d ? std::move(d->right) : Right{};
        simple(insert_at(*this, tt, q.arg(0), std::move(r)));
        break;
    }
    case 3209: {  // mach_port_peek(name, trailer_type, inout seqno) -> seqno, size, id, trailer[] (xnu-2423)
        // xnu ipc_mqueue_peek: seqno 0 = the first queued message, else the one with that seqno;
        // nothing there = KERN_FAILURE. launchd counts a service's queued messages with it.
        uint32_t name = q.arg(0), ttype = q.arg(1), seq = q.arg(2);
        int32_t kr;
        Entry* e = translate_receive(tt, name, kr);
        if (!kr && ((ttype >> 28) & 0xf) != 0) kr = KERN_INVALID_VALUE;   // MACH_RCV_TRAILER_TYPE != FORMAT_0
        const Message* msg = nullptr;
        if (!kr) {
            Port& p = *e->port;
            uint32_t idx = seq ? seq - p.seqno : 0;
            if (seq && seq < p.seqno) idx = UINT32_MAX;
            if (idx < p.queue.size()) { msg = p.queue[idx].get(); seq = p.seqno + idx; }
            else kr = KERN_FAILURE;
        }
        if (kr) { simple(kr); break; }
        static const uint8_t kTrailer[16] = {8, 12, 20, 52, 60, 64, 64, 64, 68, 68, 68, 68, 68, 68, 68, 68};   // ipc.cpp trailer_size
        uint32_t tsize = kTrailer[(ttype >> 24) & 0xf];
        uint32_t tr[17] = {};
        tr[1] = tsize; tr[2] = seq;
        tr[3] = msg->sender_euid; tr[4] = msg->sender_egid;
        tr[5] = msg->sender_euid; tr[6] = msg->sender_euid; tr[7] = msg->sender_egid; tr[8] = msg->sender_uid; tr[9] = msg->sender_gid;
        tr[10] = (uint32_t)msg->sender_pid;
        memcpy(&tr[13], &e->port->context, 8);
        Reply r(m); r.ndr(); r.u32(0); r.u32(seq); r.u32((uint32_t)msg->data.size()); r.u32((uint32_t)msg->id);
        r.u32(tsize);
        for (uint32_t i = 0; i < tsize / 4; i++) r.u32(tr[i]);
        rep = r.build();
        break;
    }
    case 3231: {  // mach_port_construct(options OOL (mach_port_options_t, 24 bytes), u64 context) -> name (xnu-2423)
        // options: flags, mpl_qlimit, reserved[2]. Flags: 0x1 CONTEXT_AS_GUARD, 0x2 QLIMIT, 0x4 TEMPOWNER,
        // 0x8 IMPORTANCE_RECEIVER, 0x10 INSERT_SEND_RIGHT, 0x20 STRICT. Guards and importance are not modeled.
        Desc* d = q.desc(0);
        uint32_t flags = 0, qlimit = 0;
        if (d && d->ool.size() >= 8) { memcpy(&flags, d->ool.data(), 4); memcpy(&qlimit, d->ool.data() + 4, 4); }
        uint32_t name = 0;
        int32_t kr = d ? ipc.allocate(tt, RIGHT_RECEIVE, name, 0) : KERN_INVALID_ARGUMENT;
        if (!kr) {   // xnu: ip_context = context (also the guard with CONTEXT_AS_GUARD); the receive trailer carries it
            int32_t k2;
            if (Entry* e = translate_receive(tt, name, k2)) {
                e->port->context = q.arg64(0);
                if (flags & 0x2) e->port->qlimit = qlimit;
            }
        }
        if (!kr && (flags & 0x10)) {
            Right s;
            kr = ipc.copyin(tt, name, 20 /* MACH_MSG_TYPE_MAKE_SEND */, s);
            if (!kr) kr = insert_at(*this, tt, name, std::move(s));
            if (kr) { ipc.drop_entry(tt, name); name = 0; }
        }
        if (trace) fprintf(stderr, "[mig]   mach_port_construct(flags 0x%x, qlimit %u, ctx 0x%llx) = %d name 0x%x\n", flags, qlimit,
                           (unsigned long long)q.arg64(0), kr, name);
        Reply r(m); r.ndr(); r.u32(kr); r.u32(kr ? 0 : name);
        rep = r.build();
        break;
    }
    case 3232: {  // mach_port_destruct(name, srdelta, u64 guard) (xnu-2423): drop -srdelta send refs, destroy receive
        uint32_t name = q.arg(0);
        int32_t srd = (int32_t)q.arg(1), kr;
        Entry* e = translate_receive(tt, name, kr);
        if (e) {
            if (srd < 0) kr = ipc.mod_refs(tt, name, RIGHT_SEND, srd);
            if (!kr) kr = ipc.mod_refs(tt, name, RIGHT_RECEIVE, -1);
        }
        simple(kr);
        break;
    }
    case 3233:    // mach_port_guard(name, u64 guard, strict) (xnu-2423)
    case 3234: {  // mach_port_unguard(name, u64 guard)
        // xnu mach_port_guard_locked: the guard IS the port context (ip_context = guard), so the
        // receive trailer's msgh_context carries it; libxpc keeps its reply object pointer there.
        // unguard clears it. Guard violations (wrong guard, strict) are not enforced.
        int32_t kr;
        Entry* e = translate_receive(tt, q.arg(0), kr);
        if (e) e->port->context = m.id == 3233 ? q.arg64(1) : 0;
        if (trace) fprintf(stderr, "[mig]   mach_port_%sguard(0x%x, 0x%llx) = %d\n", m.id == 3233 ? "" : "un", q.arg(0),
                           (unsigned long long)q.arg64(1), kr);
        simple(kr);
        break;
    }
    case 3215: {  // mach_port_extract_right(name, msgt_name) -> poly
        Right r;
        int32_t kr = ipc.copyin(tt, q.arg(0), (uint8_t)q.arg(1), r);
        if (kr) { simple(kr); break; }
        Reply rr(m); rr.port(std::move(r));
        rep = rr.build();
        break;
    }
    case 3216: {  // mach_port_set_seqno(name, seqno)
        int32_t kr;
        if (Entry* e = translate_receive(tt, q.arg(0), kr)) e->port->seqno = q.arg(1);
        simple(kr);
        break;
    }
    case 3217: {  // mach_port_get_attributes(name, flavor, count) -> count, info[]
        // xnu mach_port_get_attributes: count checked per flavor (KERN_FAILURE), then a receive right.
        uint32_t name = q.arg(0), flavor = q.arg(1), cnt = q.arg(2);
        std::vector<uint32_t> info;
        int32_t kr = KERN_SUCCESS;
        if (flavor == 1) {                                                             // MACH_PORT_LIMITS_INFO
            if (cnt < 1) kr = KERN_FAILURE;
            else if (name_valid(name))                                                 // NULL / DEAD: count 0
                if (Entry* e = translate_receive(tt, name, kr)) info = {e->port->qlimit};
        } else if (flavor == 2) {                                                      // MACH_PORT_RECEIVE_STATUS
            if (cnt < 10) kr = KERN_FAILURE;
            else if (Entry* e = translate_receive(tt, name, kr)) {
                Port& p = *e->port;
                // mps_pset is the COUNT of containing port sets (xnu-2050 mach_port.c:1654, ip_pset_count;
                // port.h: "count of containing port sets"), not a set name: O(1), no scan of the space.
                const uint32_t pset = (uint32_t)p.sets.size();
                info = {pset, p.seqno, p.mscount, p.qlimit, (uint32_t)p.queue.size(), p.sorights, p.srights ? 1u : 0u, p.pdrequest ? 1u : 0u,
                        p.nsrequest ? 1u : 0u, 0};
            }
        } else if (flavor == 3) {                                                      // MACH_PORT_DNREQUESTS_SIZE
            if (cnt < 1) kr = KERN_FAILURE;
            else if (!name_valid(name)) info = {0};
            else if (translate_receive(tt, name, kr)) info = {0};
        } else kr = KERN_INVALID_ARGUMENT;
        if (kr) { simple(kr); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u32((uint32_t)info.size());
        for (uint32_t v : info) r.u32(v);
        rep = r.build();
        break;
    }
    case 3218: {  // mach_port_set_attributes(name, flavor, count, info[])
        // xnu mach_port_set_attributes: count (FAILURE), qlimit <= MACH_PORT_QLIMIT_MAX (INVALID_VALUE), receive right.
        uint32_t name = q.arg(0), flavor = q.arg(1), cnt = q.arg(2);
        int32_t kr = KERN_SUCCESS;
        if (flavor == 1 || flavor == 3) {   // MACH_PORT_LIMITS_INFO, MACH_PORT_DNREQUESTS_SIZE
            if (cnt < 1) kr = KERN_FAILURE;
            else if (flavor == 1 && q.arg(3) > 1024) kr = KERN_INVALID_VALUE;
            else if (Entry* e = translate_receive(tt, name, kr)) { if (flavor == 1) e->port->qlimit = q.arg(3); }
        } else if (flavor == 4 || flavor == 5) {   // MACH_PORT_TEMPOWNER, MACH_PORT_IMPORTANCE_RECEIVER (iOS 6 kernel, not in xnu-2050): importance not modelled
            if (!name_valid(name)) kr = KERN_INVALID_RIGHT;
            else translate_receive(tt, name, kr);
        } else kr = KERN_INVALID_ARGUMENT;
        simple(kr);
        break;
    }
    case 3222: {  // mach_port_get_srights(name) -> srights
        Entry* e = tt.space.find(q.arg(0));
        Reply r(m); r.ndr(); r.u32(e ? 0 : KERN_INVALID_NAME); r.u32(e && e->port ? e->port->srights : 0);
        rep = r.build();
        break;
    }
    case 3228: {  // mach_port_get_context(name) -> context (u64; u32 with Os::port_context32)
        Entry* e = tt.space.find(q.arg(0));
        Reply r(m); r.ndr(); r.u32(e ? 0 : KERN_INVALID_NAME);
        uint64_t ctx = e && e->port ? e->port->context : 0;
        if (profile::os().port_context32) r.u32((uint32_t)ctx); else r.u64(ctx);
        rep = r.build();
        break;
    }
    case 3229: {  // mach_port_set_context(name, u64; u32 with Os::port_context32)
        Entry* e = tt.space.find(q.arg(0));
        if (e && e->port) e->port->context = profile::os().port_context32 ? q.arg(1) : q.arg64(1);
        simple(e ? 0 : KERN_INVALID_NAME);
        break;
    }

    // ---- task ----
    case 3402: {  // task_threads -> act_list[] (OOL ports)
        std::vector<Right> v;
        for (Thread* th : tt.threads) v.push_back(send_right(th->port));
        uint32_t cnt = (uint32_t)v.size();
        Reply r(m); r.ool_ports(std::move(v), PORT_SEND); r.ndr(); r.u32(cnt);
        rep = r.build();
        break;
    }
    case 3403: {  // mach_ports_register(init_port_set[])
        Desc* d = q.desc(0);
        for (int i = 0; i < 3; i++) tt.registered[i].reset();
        if (d)
            for (size_t i = 0; i < d->ports.size() && i < 3; i++) {
                tt.registered[i] = d->ports[i].port;
                ipc.release(d->ports[i]);
            }
        simple(0);
        break;
    }
    case 3404: {  // mach_ports_lookup -> init_port_set[]
        std::vector<Right> v;
        for (auto& p : tt.registered) v.push_back(send_right(p));
        Reply r(m); r.ool_ports(std::move(v), PORT_SEND); r.ndr(); r.u32(3);
        rep = r.build();
        break;
    }
    case 3405: {  // task_info(flavor, count) -> count, info[]
        // ARM layouts (task_info.h, pack(4)); a short count is KERN_INVALID_ARGUMENT, the reply count
        // is the flavor's own. CPU times are not tracked (zero).
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        uint32_t info[16] = {};
        uint32_t n = 0;
        uint64_t vsize = 0;
        {
            std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
            for (uint8_t p : tt.mem->prot_table()) vsize += (p & mem::Mapped) ? mem::kPageSize : 0;
        }
        const uint64_t rss = vsize / 2;   // no resident-set accounting: a plausible half
        switch (flavor) {
        case 4: case 6:   // TASK_BASIC_INFO_32 / TASK_BASIC2_INFO_32: suspend, vsize, rsize, user_time, system_time, policy
            n = 8; info[1] = (uint32_t)std::min<uint64_t>(vsize, 0xffffffffu); info[2] = (uint32_t)rss; info[7] = 1; break;   // POLICY_TIMESHARE
        case 5: case 18:  // task_basic_info_64 / _64_2: u64 vsize and rsize
            n = 10; memcpy(&info[1], &vsize, 8); memcpy(&info[3], &rss, 8); info[9] = 1; break;
        case 20:          // MACH_TASK_BASIC_INFO: vsize, rsize, rsize_max, user_time, system_time, policy, suspend_count
            n = 12; memcpy(&info[0], &vsize, 8); memcpy(&info[2], &rss, 8); memcpy(&info[4], &rss, 8); info[10] = 1; break;
        case 1: n = 8; break;    // TASK_ABSOLUTETIME_INFO
        case 2: n = 8; break;    // TASK_EVENTS_INFO
        case 3: n = 4; break;    // TASK_THREAD_TIMES_INFO
        case 7: n = 8; break;    // TASK_KERNELMEMORY_INFO
        case 13: n = 2; info[0] = tt.euid; info[1] = tt.egid; break;   // TASK_SECURITY_TOKEN
        case 15:          // TASK_AUDIT_TOKEN: auid, euid, egid, ruid, rgid, pid, asid, pidversion
            n = 8; info[0] = tt.uid; info[1] = tt.euid; info[2] = tt.egid; info[3] = tt.uid; info[4] = tt.gid; info[5] = (uint32_t)tt.pid; info[7] = (uint32_t)tt.pid + 1; break;
        case 16: n = 4; break;   // TASK_AFFINITY_TAG_INFO
        case 17:          // TASK_DYLD_INFO: all_image_info_addr/size (u64), format (0 = 32-bit); legacy count 4 has no format
            n = cnt == 4 ? 4 : 5; info[0] = dyld_info_addr; info[2] = dyld_info_size; break;
        default: simple(KERN_INVALID_ARGUMENT); break;
        }
        if (!n) break;
        if (cnt < n) { simple(KERN_INVALID_ARGUMENT); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        rep = r.build();
        break;
    }
    case 3409: {  // task_get_special_port(which) -> port
        uint32_t which = q.arg(0);
        PortRef p;
        if (which == 1) p = tt.self;                       // TASK_KERNEL_PORT
        else if (which == 2) p = host_port;                // TASK_HOST_PORT
        else if (which < 8) p = tt.special[which];
        Reply r(m); r.port(send_right(p));
        rep = r.build();
        if (trace) fprintf(stderr, "[mig]   task_get_special_port(%u) -> %s\n", which, p ? p->label.c_str() : "null");
        break;
    }
    case 3410: {  // task_set_special_port(which, port)
        uint32_t which = q.arg(0);
        Desc* d = q.desc(0);
        if (which < 8 && which != 1 && d) {
            tt.special[which] = d->right.port;
            ipc.release(d->right);
        }
        simple(0);
        break;
    }
    case 3412: {  // thread_create_running(flavor, count, state[]) -> child_act
        // iOS 3 libSystem's pthread_create on ARM (no bsdthread_register): it maps the stack and
        // pthread itself and starts the thread at _pthread_body with an ARM_THREAD_STATE.
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        if (flavor != 1 || cnt < 17) { simple(KERN_INVALID_ARGUMENT); break; }
        uint32_t st[17];
        for (int i = 0; i < 17; i++) st[i] = q.arg(2 + i);
        Thread* nt = create_thread(tt, true, [st](cpu::Cpu& c) {
            for (int i = 0; i < 15; i++) c.set_reg(i, st[i]);
            uint32_t pc = st[15];
            bool thumb = (st[16] & 0x20) || (pc & 1);
            c.set_reg(15, pc & ~1u);
            c.set_cpsr(0x10 | (thumb ? 0x20 : 0));
        });
        Reply r(m); r.port(send_right(nt->port));
        rep = r.build();
        if (trace) fprintf(stderr, "[thr] thread_create_running pc 0x%x sp 0x%x r0 0x%x -> tid %llu\n", st[15], st[13], st[0], (unsigned long long)nt->tid);
        break;
    }
    case 3411: {  // thread_create -> child_act, suspended until thread_resume (iOS 3 apps)
        auto ps = std::make_shared<PendingStart>();
        Task* owner = &tt;
        Thread* nt = create_thread(tt, true, [ps, owner](cpu::Cpu& c) {
            std::unique_lock<std::mutex> lk(ps->mu);
            while (!ps->resumed && !owner->exiting) ps->cv.wait_for(lk, std::chrono::milliseconds(100));
            for (int i = 0; i < 15; i++) c.set_reg(i, ps->st[i]);
            uint32_t pc = ps->st[15];
            bool thumb = (ps->st[16] & 0x20) || (pc & 1);
            c.set_reg(15, pc & ~1u);
            c.set_cpsr(0x10 | (thumb ? 0x20 : 0));
        });
        nt->pending = ps;
        Reply r(m); r.port(send_right(nt->port));
        rep = r.build();
        if (trace) fprintf(stderr, "[thr] thread_create (suspended) -> tid %llu\n", (unsigned long long)nt->tid);
        break;
    }
    case 3413: {  // task_set_exception_ports(mask, port, behavior, flavor): kept, but nothing raises exceptions
        uint32_t mask = q.arg(0), behavior = q.arg(1), flavor = q.arg(2);
        Desc* d = q.desc(0);
        if (mask & ~0x3ffeu) { simple(KERN_INVALID_ARGUMENT); break; }   // EXC_MASK_VALID
        for (uint32_t i = 1; i < 14; i++)
            if (mask & (1u << i)) { tt.exc[i].port = d ? d->right.port : nullptr; tt.exc[i].behavior = behavior; tt.exc[i].flavor = flavor; }
        if (d) ipc.release(d->right);
        simple(0);
        break;
    }
    case 3414: {  // task_get_exception_ports(mask): like xnu with no handlers, one null-port entry carrying the mask
        // iOS 6 libxpc aborts when the call fails; the client insists on exactly 32 port descriptors (MIG_TYPE_ERROR else).
        // Entries with the same handler, behavior and flavor merge their masks, as xnu does.
        uint32_t want = q.arg(0);
        std::vector<uint32_t> masks, behs, flavs;
        std::vector<PortRef> ports;
        for (uint32_t i = 1; i < 14; i++) {
            if (!(want & (1u << i)) || !tt.exc[i].port) continue;
            size_t j = 0;
            while (j < ports.size() && !(ports[j] == tt.exc[i].port && behs[j] == tt.exc[i].behavior && flavs[j] == tt.exc[i].flavor)) j++;
            if (j == ports.size()) { ports.push_back(tt.exc[i].port); masks.push_back(0); behs.push_back(tt.exc[i].behavior); flavs.push_back(tt.exc[i].flavor); }
            masks[j] |= 1u << i;
        }
        if (ports.empty()) { ports.push_back(nullptr); masks.push_back(want); behs.push_back(1); flavs.push_back(13); }   // no handlers: one null entry
        Reply r(m);
        for (int i = 0; i < 32; i++) r.port((size_t)i < ports.size() ? send_right(ports[i]) : Right{});
        r.ndr(); r.u32((uint32_t)ports.size());
        for (uint32_t v : masks) r.u32(v);
        for (uint32_t v : behs) r.u32(v);
        for (uint32_t v : flavs) r.u32(v);
        rep = r.build();
        break;
    }
    case 3418: {  // semaphore_create(policy, value) -> semaphore
        if ((int32_t)q.arg(1) < 0 || q.arg(0) > 7) { simple(KERN_INVALID_ARGUMENT); break; }   // value < 0, policy > SYNC_POLICY_MAX
        PortRef s = new_semaphore(*this, (int)q.arg(1));
        Reply r(m); r.port(send_right(s));
        rep = r.build();
        break;
    }
    case 3419: {  // semaphore_destroy(semaphore)
        Desc* d = q.desc(0);
        auto* sem = d && d->right.port ? dynamic_cast<Semaphore*>(d->right.port->kobj.get()) : nullptr;
        bool ok = sem != nullptr;
        if (sem) { sem->terminated = true; ipc.cv.notify_key(sem); }   // waiters return KERN_TERMINATED
        if (d) ipc.release(d->right);
        simple(ok ? KERN_SUCCESS : KERN_INVALID_ARGUMENT);
        break;
    }

    // ---- thread ----
    case 3600: {  // thread_terminate (iOS 3 pthread_exit on ARM: thread_terminate(mach_thread_self()))
        Thread* th = target_thread;
        if (!th) { simple(KERN_INVALID_ARGUMENT); break; }
        if (trace) fprintf(stderr, "[thr] thread_terminate tid %llu (from tid %llu)\n", (unsigned long long)th->tid, (unsigned long long)thread().tid);
        th->terminate = true;
        th->port_dies = true;   // iOS 3 _pthread_reap_thread polls mach_port_type until the name is dead
        if (th == &thread()) cpu().halt();
        else kick(*th);
        simple(0);
        break;
    }
    case 3604: {  // thread_set_state(flavor, count, state[]): only before a thread_create'd thread first runs
        Thread* th = target_thread;
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        auto ps = th ? th->pending : nullptr;
        if (!ps || flavor != 1 || cnt < 17) { simple(th ? KERN_FAILURE : KERN_INVALID_ARGUMENT); break; }
        std::lock_guard<std::mutex> lk(ps->mu);
        for (int i = 0; i < 17; i++) ps->st[i] = q.arg(2 + i);
        simple(0);
        break;
    }
    case 3606: {  // thread_resume: starts a thread_create'd thread; else drops one suspend (xnu: KERN_FAILURE at 0)
        Thread* th = target_thread;
        int32_t kr = th ? KERN_FAILURE : KERN_INVALID_ARGUMENT;
        if (th && th->pending) {
            auto ps = th->pending;
            th->pending.reset();
            { std::lock_guard<std::mutex> lk(ps->mu); ps->resumed = true; }
            ps->cv.notify_all();
            kr = KERN_SUCCESS;
            if (trace) fprintf(stderr, "[thr] thread_resume tid %llu pc 0x%x\n", (unsigned long long)th->tid, ps->st[15]);
        } else if (th && th->suspend_count > 0) {
            if (--th->suspend_count == 0) ipc.cv.notify_key(&th->suspend_count);
            kr = KERN_SUCCESS;
        }
        simple(kr);
        break;
    }
    case 3605:    // thread_suspend: the target stops at its next Jit exit or syscall return
        if (Thread* th = target_thread; th && !th->pending) {
            th->suspend_count++;
            if (th != current() && th->cpu) th->cpu->halt();
        }
        simple(0);
        break;
    case 3603: {  // thread_get_state(flavor, count) -> count, state[]
        // The target's registers from its Jit (cpu::Cpu::save). A thread blocked in a syscall or
        // trap (most of them: mach_msg, semaphores, kevent) is outside its Jit, so this is its
        // exact user state at the svc. For one running guest code it is the state at its last Jit
        // exit (best effort unless the thread was thread_suspend'ed).
        // ARM_THREAD_STATE (1): r0-r12, sp, lr, pc, cpsr (17); ARM_VFP_STATE (2): s0-s63, fpscr
        // (65); ARM_EXCEPTION_STATE (3): exception, fsr, far (3, zero); others zero.
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        uint32_t st[68] = {};
        uint32_t n = 0;
        cpu::Context c;
        bool have = false;
        Thread* th = target_thread;
        if (th && th->task->mem && th->task->mem->is64 && flavor == 6) {
            // ARM_THREAD_STATE64 (6): x0-x28, fp, lr, sp, pc (u64), cpsr, pad (68 words). xnu stops a running target
            // (thread_get_state -> thread_hold/thread_stop) so the state is current; objc's method-cache collector
            // depends on it (_collecting_in_critical: a stale or zero pc lets it free a cache another thread reads).
            // Same here: halt the target's Jit and wait until it is out of guest code or parked in a syscall.
            bool stopped = true;
            if (th != current() && th->cpu && !th->task->zombie) {
                th->suspend_count++;
                th->cpu->halt();
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
                while (th->cpu->in_guest() && th->in_sys.load() == 0 && std::chrono::steady_clock::now() < until)
                    std::this_thread::yield();
                stopped = !th->cpu->in_guest() || th->in_sys.load() != 0;
            }
            {
                std::lock_guard<std::mutex> tg(threads_mu);
                if (stopped && th->cpu && !th->task->zombie) { th->cpu->save(c); have = true; }
            }
            if (th != current() && th->suspend_count > 0 && --th->suspend_count == 0) ipc.cv.notify_key(&th->suspend_count);
            if (!have || cnt < 68) { simple(have ? KERN_INVALID_ARGUMENT : KERN_FAILURE); break; }
            memcpy(st, c.a64.x, 29 * 8);
            memcpy(st + 58, &c.a64.x[29], 8);
            memcpy(st + 60, &c.a64.x[30], 8);
            memcpy(st + 62, &c.a64.sp, 8);
            memcpy(st + 64, &c.a64.pc, 8);
            st[66] = c.a64.pstate;
            Reply r(m); r.ndr(); r.u32(0); r.u32(68);
            for (uint32_t i = 0; i < 68; i++) r.u32(st[i]);
            rep = r.build();
            break;
        }
        {
            std::lock_guard<std::mutex> tg(threads_mu);   // a dying thread hands its Jit to spare_cpu under it
            if (th && th->cpu && !th->task->zombie) { th->cpu->save(c); have = true; }
        }
        if (flavor == 1) { if (have) { memcpy(st, c.r, 64); st[16] = c.cpsr; } n = 17; }
        else if (flavor == 2) { if (have) { memcpy(st, c.ext, 256); st[64] = c.fpscr; } n = 65; }
        else if (flavor == 3) n = 3;
        else n = std::min<uint32_t>(cnt, 65);
        if (!th) { simple(KERN_INVALID_ARGUMENT); break; }
        if (n > cnt) n = cnt;
        Reply r(m); r.ndr(); r.u32(0); r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(st[i]);
        rep = r.build();
        break;
    }
    case 3612: {  // thread_info(flavor, count)
        // xnu thread_info_internal: a short count is KERN_INVALID_ARGUMENT; the reply count is the
        // flavor's own. Thread CPU times are not tracked (zero).
        Thread* th = target_thread;
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        uint32_t info[10] = {};
        uint32_t n = 0;
        int32_t kr = KERN_SUCCESS;
        if (!th) kr = KERN_INVALID_ARGUMENT;
        else if (flavor == 3) {            // THREAD_BASIC_INFO: user_time, system_time, cpu_usage, policy, run_state, flags, suspend_count, sleep_time
            n = 10;
            bool waiting = th != &thread() && th->in_sys.load() != 0;
            info[5] = 1;                                                     // POLICY_TIMESHARE
            info[6] = th->suspend_count > 0 ? 5 : waiting ? 2 : 1;           // TH_STATE_STOPPED / WAITING / RUNNING
            info[8] = (uint32_t)th->suspend_count;
        } else if (flavor == 4) {          // THREAD_IDENTIFIER_INFO: thread_id, thread_handle, dispatch_qaddr (u64 each)
            n = 6; memcpy(&info[0], &th->tid, 8);
        } else if (flavor == 10) {         // THREAD_SCHED_TIMESHARE_INFO: max, base, cur priority, depressed, depress_priority
            n = 5; info[0] = 63; info[1] = 31; info[2] = 31; info[4] = (uint32_t)-1;
        } else if (flavor == 11 || flavor == 12) {   // RR / FIFO info: the thread is timeshare
            kr = cnt < (flavor == 11 ? 5u : 4u) ? KERN_INVALID_ARGUMENT : 66;   // KERN_INVALID_POLICY
        } else kr = KERN_INVALID_ARGUMENT;
        if (!kr && cnt < n) kr = KERN_INVALID_ARGUMENT;
        if (kr) { simple(kr); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        rep = r.build();
        break;
    }
    case 3616: {  // thread_policy(policy, base[], set_limit): accept
        qos::log_req("pid=%d exe=%s tid=%llu thread_policy target=%llu policy=%u base0=%u", sender.pid, sender.exe.c_str(), (unsigned long long)thread().tid,
                     (unsigned long long)(target_thread ? target_thread->tid : 0), q.arg(0), q.arg(2));   // R5b: log only
        simple(0);
        break;
    }
    case 3617: {  // thread_policy_set(flavor, info[], count): accepted, nothing stored (R5b: logged only)
        qos::log_req("pid=%d exe=%s tid=%llu thread_policy_set target=%llu flavor=%u count=%u info=%u,%u,%u,%u", sender.pid, sender.exe.c_str(),
                     (unsigned long long)thread().tid, (unsigned long long)(target_thread ? target_thread->tid : 0), q.arg(0), q.arg(1),
                     q.arg(2), q.arg(3), q.arg(4), q.arg(5));
        simple(0);
        break;
    }
    case 3618: {                  // thread_policy_get(flavor, count, get_default) -> count, info, get_default
        // xnu thread_policy_get: flavors 1..3, defaults only (thread_policy_set stores nothing).
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        uint32_t info[4] = {};
        uint32_t n = 0;
        if (flavor == 1) { n = 1; info[0] = 1; }                   // THREAD_EXTENDED_POLICY: timeshare
        else if (flavor == 2) { n = 4; info[3] = 1; }              // TIME_CONSTRAINT: period, computation, constraint 0, preemptible
        else if (flavor == 3) n = 1;                               // PRECEDENCE: importance 0
        if (!n || cnt < n) { simple(KERN_INVALID_ARGUMENT); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        r.u32(1);   // get_default
        rep = r.build();
        break;
    }

    // ---- mach_vm (32-bit libSystem: 32-bit address/size fields) ----
    case 3801:    // vm_allocate (same 32-bit layout)
    case 4800: {  // mach_vm_allocate(inout address, size, flags)
        uint32_t addr = q.arg(0), size = q.arg(1), flags = q.arg(2);
        int err = 0;
        uint32_t where = 0;
        if (flags & 1) addr = 0; else addr &= ~0xfffu;   // as xnu (see the 64-bit form)
        if (size == 0) {}
        else if (!(flags & 1) && addr == 0) err = 1;  // fixed at page zero
        // Fixed without VM_FLAGS_OVERWRITE (0x4000) fails on an occupied range (malloc's realloc
        // grows large blocks in place this way).
        else if (!(flags & 1) && !(flags & 0x4000)) where = map_fixed_if_free(*this, tt, addr, size, err);
        else where = do_mmap(tt, addr, size, 3, (flags & 1) ? 0x1002 : 0x1012, -1, 0, err);
        Reply r(m); r.ndr(); r.u32(err ? KERN_NO_SPACE : 0); r.u32(where);
        rep = r.build();
        if (trace) fprintf(stderr, "[mig]   vm_allocate(0x%x, 0x%x, flags %u) = 0x%x\n", addr, size, flags, where);
        break;
    }
    case 3802:    // vm_deallocate
    case 4801: {  // mach_vm_deallocate(address, size)
        uint32_t addr = q.arg(0), size = q.arg(1);
        if (size) { check_stack_unmap(tt, addr, size, "vm_deallocate"); tt.mem->unmap(addr, size); invalidate(tt, addr, size, Inval::VmDealloc); }
        simple(0);
        break;
    }
    case 3808:      // vm_copy (iOS 6 libsystem_kernel; same 32-bit layout)
    case 4807:      // mach_vm_copy(source, size, dest) within the target task
    case 104807: {  // iOS 6: u64 source, size, dest
        const bool w = mid == 104807;
        uint64_t src = w ? abi64::win(q.arg64(0)) : q.arg(0), size = w ? q.arg64(2) : q.arg(1), dst = w ? abi64::win(q.arg64(4)) : q.arg(2);
        if (size > (64u << 20) || src + size > 0x100000000ull || dst + size > 0x100000000ull) { simple(KERN_INVALID_ADDRESS); break; }
        std::vector<uint8_t> buf(size);
        bool ok = tt.mem->read((uint32_t)src, buf.data(), size) && tt.mem->write((uint32_t)dst, buf.data(), size);
        if (ok) invalidate(tt, (uint32_t)dst, (uint32_t)size, Inval::VmWrite);
        simple(ok ? 0 : KERN_INVALID_ADDRESS);
        break;
    }
    case 3809:      // vm_read_overwrite
    case 4808:      // mach_vm_read_overwrite(address, size, data) -> outsize: target task -> sender
    case 104808: {  // iOS 6: u64 address, size, data -> u64 outsize
        const bool w = mid == 104808;
        uint64_t src = w ? abi64::win(q.arg64(0)) : q.arg(0), size = w ? q.arg64(2) : q.arg(1), dst = w ? abi64::win(q.arg64(4)) : q.arg(2);
        if (size > (64u << 20) || src + size > 0x100000000ull || dst + size > 0x100000000ull) { simple(KERN_INVALID_ADDRESS); break; }
        std::vector<uint8_t> buf(size);
        bool ok = tt.mem->read((uint32_t)src, buf.data(), size) && sender.mem->write((uint32_t)dst, buf.data(), size);
        if (!ok) { simple(KERN_INVALID_ADDRESS); break; }
        Reply r(m); r.ndr(); r.u32(0);
        if (w) r.u64(size); else r.u32((uint32_t)size);
        rep = r.build();
        break;
    }
    case 3805:
    case 4804:      // mach_vm_read(address, size) -> OOL data, dataCnt: target task -> sender
    case 104804: {  // iOS 6: u64 address, size
        const bool w = mid == 104804;
        uint64_t src = w ? abi64::win(q.arg64(0)) : q.arg(0), size = w ? q.arg64(2) : q.arg(1);
        if (size > (64u << 20) || src + size > 0x100000000ull) { simple(KERN_INVALID_ADDRESS); break; }
        std::vector<uint8_t> buf(size);
        if (!tt.mem->read((uint32_t)src, buf.data(), size)) { simple(KERN_INVALID_ADDRESS); break; }
        Reply r(m); r.ool(std::move(buf)); r.ndr(); r.u32((uint32_t)size);
        rep = r.build();
        break;
    }
    case 3800:      // vm_region(inout address, flavor, infoCnt): iOS 6 CoreAnimation queries client OOL regions with it
    case 3824:      // vm_region_64 (same layout; flavor 10 is converted to 9)
    case 4816:      // iOS 4 mach_vm_region (32-bit layout)
    case 104816: {  // iOS 6 mach_vm_region(inout u64 address, flavor, infoCnt) -> u64 address, u64 size, info[], object_name
        const bool w = mid == 104816;
        uint64_t addr = w ? abi64::win(q.arg64(0)) : q.arg(0);
        uint32_t flavor = q.arg(w ? 2 : 1), cnt = q.arg(w ? 3 : 2);
        if (mid != 3800 && flavor == 10) flavor = 9;   // xnu legacy conversion
        std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
        Region rg;
        if (!find_region(*tt.mem, addr, rg)) { simple(KERN_INVALID_ADDRESS); break; }
        uint32_t info[16];
        uint32_t n = region_info(flavor, cnt, rg, info);
        if (!n) { simple(KERN_INVALID_ARGUMENT); break; }
        Reply r(m); r.port(Right{}); r.ndr();
        if (w) { r.u64(abi64::out(*tt.mem, rg.start)); r.u64(rg.end - rg.start); } else { r.u32((uint32_t)rg.start); r.u32((uint32_t)(rg.end - rg.start)); }
        r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        rep = r.build();
        if (trace) fprintf(stderr, "[mig]   vm_region(0x%llx, flavor %u) = [0x%llx, 0x%llx) prot %u\n", (unsigned long long)addr, flavor, (unsigned long long)rg.start, (unsigned long long)rg.end, rg.prot);
        break;
    }
    case 3821:      // vm_region_recurse(inout address, inout nesting_depth, infoCnt): vm_region_submap_info
    case 3822:      // vm_region_recurse_64
    case 104815: {  // iOS 6 mach_vm_region_recurse(inout u64 address, inout depth, infoCnt) -> u64 address, u64 size, depth, info[]
        const bool w = mid == 104815;
        uint64_t addr = w ? abi64::win(q.arg64(0)) : q.arg(0);
        uint32_t cnt = q.arg(w ? 3 : 2);
        int kind = mid == 3821 ? 0 : 1;   // 15-word / 16-word info, or the 12-word short form
        if (cnt < (kind == 0 ? 15u : 12u)) { simple(KERN_INVALID_ARGUMENT); break; }
        if (kind == 1 && cnt < 16) kind = 2;
        std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
        Region rg;
        if (!find_region(*tt.mem, addr, rg)) { simple(KERN_INVALID_ADDRESS); break; }
        uint32_t info[16];
        uint32_t n = submap_info(kind, rg, info);
        Reply r(m); r.ndr(); r.u32(0);
        if (w) { r.u64(abi64::out(*tt.mem, rg.start)); r.u64(rg.end - rg.start); } else { r.u32((uint32_t)rg.start); r.u32((uint32_t)(rg.end - rg.start)); }
        r.u32(0); r.u32(n);   // nesting depth reached (no submaps), info count
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        rep = r.build();
        break;
    }
    case 3825:    // mach_make_memory_entry_64 (iOS 6; same layout)
    case 4817: {  // _mach_make_memory_entry(inout u64 size, u64 offset, permission, parent) -> u64 size, object_handle
        uint64_t size = q.arg64(0), off = abi64::win(q.arg64(2));   // 64-bit task: a va -> window offset
        uint32_t perm = q.arg(4);
        Desc* parent = q.desc(0);
        bool create = perm & 0x20000;   // MAP_MEM_NAMED_CREATE: a new zero-filled object, not task memory
        if ((parent && parent->right.port) || !size || (!create && off + size > 0x100000000ull)) { simple(KERN_INVALID_ARGUMENT); break; }
        if (!create) {
            // mach_make_memory_entry_64 (vm_user.c): the start must be mapped (vm_map_lookup_locked,
            // else KERN_INVALID_ADDRESS) with the asked protections unless VM_PROT_IS_MASK (0x40)
            // (else KERN_INVALID_RIGHT); the object stops at the first page that is not, and the
            // reply carries the shorter size. Guard pages (prot 0) used to be aliased here, and a
            // later copy through the alias faulted on the host (Flurry walks memory this way).
            const uint8_t want = (perm & 0x40) ? 0 : (perm & 7);
            std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
            const auto& pt = tt.mem->prot_table();
            auto ok = [&](uint64_t p) { return p < pt.size() && (pt[p] & mem::Mapped) && (pt[p] & want) == want && (pt[p] & 7); };
            uint64_t p0 = off >> 12, pe = (off + size + 0xfff) >> 12, p = p0;
            if (p0 >= pt.size() || !(pt[p0] & mem::Mapped)) { simple(KERN_INVALID_ADDRESS); break; }
            if (!ok(p0)) { simple(KERN_INVALID_RIGHT); break; }
            while (p < pe && ok(p)) p++;
            if (p < pe) size = (p << 12) - off;
        }
        const uint64_t hp = tt.mem->host_page();
        auto e = std::make_shared<MemEntryObj>();
        if (create) {
            e->hlen = (size_t)((size + hp - 1) & ~(hp - 1));
            e->host = host_alloc(e->hlen);
            e->delta = 0;
        } else {
            uint64_t hs = off & ~(hp - 1), he = (off + size + hp - 1) & ~(hp - 1);
            e->hlen = (size_t)(he - hs);
#ifdef IOS_USER_SOFT_MMU   // web: no host pages to alias (share_range + MemObject entries: not done)
            e->host = nullptr;
#elif defined(IOSUSER_SOFTMEM)
            {   // soft-table memory: move the range into a host-contiguous shared region, then alias that
                uint8_t* sp = share_range_quiesced(*this, tt, (uint32_t)hs, (uint32_t)e->hlen);
                e->host = sp ? host_alias(sp, e->hlen) : nullptr;
            }
#else
            e->host = host_alias(tt.mem->host_pages((uint32_t)hs), e->hlen);
            if (e->host) tt.mem->note_exported((uint32_t)off, (uint32_t)size);   // a later unmap must not zero it through the alias
#endif
            e->delta = (uint32_t)(off - hs);
        }
        e->size = (uint32_t)size;
        if (!e->host) { simple(KERN_FAILURE); break; }
        PortRef p = ipc.new_port("mem_entry", e);
        Reply r(m); r.port(send_right(p)); r.ndr(); r.u64(size);
        rep = r.build();
        static const bool etrace = getenv("IOSUSER_MEMENTRY_TRACE") != nullptr;
        if (trace || etrace) fprintf(stderr, "[mig]   pid %d make_memory_entry(0x%llx, 0x%llx, perm 0x%x) host %p\n", tt.pid, (unsigned long long)off, (unsigned long long)size, perm, e->host);
        break;
    }
    case 3814:    // vm_remap (iOS 6 libsystem_kernel; same 32-bit layout): libobjc's block trampolines
    case 4813: {  // mach_vm_remap(inout target_address, size, mask, flags, src_task, src_address, copy, inheritance) -> addr, cur, max
        // iOS 6 mach_vm_remap (4813) has 64-bit target_address / size / mask / src_address (two words
        // each) and a 64-bit address in the reply; vm_remap (3814) is 32-bit. CoreAnimation's render
        // server maps every client CA::Render::Shmem (layer backing stores) this way.
        const bool w64 = m.id == 4813 && profile::mig64();
        uint32_t taddr = q.arg(0), size = w64 ? q.arg(2) : q.arg(1), mask = w64 ? q.arg(4) : q.arg(2),
                 flags = w64 ? q.arg(6) : q.arg(3), saddr = w64 ? q.arg(7) : q.arg(4), copy = w64 ? q.arg(9) : q.arg(5);
        Desc* d = q.desc(0);
        TaskObj* so = (d && d->right.port) ? dynamic_cast<TaskObj*>(d->right.port->kobj.get()) : nullptr;
        Task* st = so ? so->t : nullptr;
        if (!st || !st->mem || !size) { simple(KERN_INVALID_ARGUMENT); break; }
        uint32_t where = 0;
        int err = 0;
        const uint32_t hp = tt.mem->host_page();
        // A fixed target at a different offset within a host page than the source cannot share
        // host pages: copy instead (libobjc's imp_implementationWithBlock remaps its read-only
        // trampoline text page right after a 4 KB data page; the shared path would fail there and
        // could map a whole host page over the neighbouring guest pages before giving up).
        bool misaligned = !(flags & 1) && ((taddr ^ saddr) & (hp - 1));
        if (copy || misaligned || (saddr & (mem::kPageSize - 1))) {
            static const bool rtrace = getenv("IOSUSER_REMAP_TRACE") != nullptr;
            if (rtrace) fprintf(stderr, "[remap] COPY src pid %d 0x%x size 0x%x copy %u misaligned %d flags 0x%x taddr 0x%x\n", st->pid, saddr, size, copy, (int)misaligned, flags, taddr);
            std::vector<uint8_t> buf(size);
            if (!st->mem->read(saddr, buf.data(), size)) { simple(KERN_INVALID_ADDRESS); break; }
            if (flags & 1) {
                std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
                uint32_t align = mask + 1 > mem::kPageSize ? mask + 1 : mem::kPageSize;
                uint32_t len = (size + mem::kPageMask) & ~mem::kPageMask;
                where = tt.mem->find_free(len + align, tt.mmap_hint);
                if (where) { where = (where + align - 1) & ~(align - 1); tt.mem->map(where, len, 3); }
            } else if (!(flags & 0x4000)) {
                // Fixed without VM_FLAGS_OVERWRITE fails on an occupied range (as vm_allocate /
                // vm_map); MAP_FIXED here used to map over whatever was there.
                where = map_fixed_if_free(*this, tt, taddr, size, err);
                if (err) where = 0;
            } else {
                where = do_mmap(tt, taddr, size, 3, 0x1012, -1, 0, err);
                if (err) where = 0;
            }
            if (where) { tt.mem->write(where, buf.data(), size); invalidate(tt, where, size, Inval::VmMap); }
        } else {
            // Shared: remap the enclosing host pages; the result keeps the in-page offset.
            uint32_t hs = saddr & ~(hp - 1), delta = saddr - hs;
            uint32_t hlen = (delta + size + hp - 1) & ~(hp - 1);
            uint32_t from = (flags & 1) ? 0x10000000 : ((taddr - delta) & ~(hp - 1));
#ifdef IOSUSER_SOFTMEM
            uint8_t* shp = share_range_quiesced(*this, *st, hs, hlen);
            uint32_t a = shp ? tt.mem->map_shared(shp, hlen, 3, from) : 0;
#else
            uint32_t a = tt.mem->map_shared_from(*st->mem, hs, hlen, 3, from);
#endif
            if (a && !(flags & 1) && a + delta != taddr) { tt.mem->unmap_shared(a, hlen); a = 0; }
            where = a ? a + delta : 0;
            if (where) invalidate(tt, a, hlen, Inval::VmMap);
#if !defined(IOSUSER_SOFTMEM) && !defined(IOS_USER_SOFT_MMU)
            if (where) st->mem->note_exported(saddr, size);   // source unmaps must not zero the shared pages (mem/guest_mem.h)
#endif
        }
        if (!where) { simple(KERN_NO_SPACE); break; }
        Reply r(m); r.ndr(); r.u32(0); if (w64) r.u64(abi64::out(*tt.mem, where)); else r.u32(where); r.u32(3); r.u32(7);
        rep = r.build();
        if (trace) fprintf(stderr, "[mig]   vm_remap(src pid %d 0x%x, 0x%x, copy %u, flags 0x%x) = 0x%x\n", st->pid, saddr, size, copy, flags, where);
        break;
    }
    case 3803:  // vm_protect
    case 4802:  // mach_vm_protect(address, size, set_maximum, new_protection)
        simple(vm_protect_range(tt, q.arg(0), q.arg(1), q.arg(2) != 0, q.arg(3)));
        break;
    case 3804: {  // vm_inherit(address, size, new_inheritance), 32-bit layout (iOS 5 libSystem)
        uint32_t a = q.arg(0), sz = q.arg(1), v = q.arg(2);
        if ((uint64_t)a + sz > 0xffffffffull || v > 3) { simple(KERN_INVALID_ARGUMENT); break; }
        simple(range_mapped(tt, a, sz) ? KERN_SUCCESS : KERN_INVALID_ADDRESS);
        break;
    }
    case 3812:    // vm_map (iOS 6; same 32-bit layout as mach_vm_map)
    case 4811: {  // mach_vm_map(inout address, size, mask, flags, object; offset, copy, cur, max, inherit): anonymous or a memory entry
        // iOS 6 mach_vm_map (4811) has mach_vm_address_t / size / mask as two words each; vm_map (3812) is 32-bit.
        const bool w64 = m.id == 4811 && profile::mig64();
        uint32_t addr = q.arg(0), size = w64 ? q.arg(2) : q.arg(1), mask = w64 ? q.arg(4) : q.arg(2), flags = w64 ? q.arg(6) : q.arg(3);
        Desc* d = q.desc(0);
        const uint8_t* copy_src = nullptr;   // copy = TRUE: private copy of the entry's bytes
        if (d && d->right.port) {
            // Memory entry: share its host pages into the target. The offset is vm_offset_t
            // (32-bit) in vm_map but memory_object_offset_t (64-bit) in mach_vm_map; `copy`
            // follows it (vm_map.defs / mach_vm.defs).
            MemEntryObj* me = dynamic_cast<MemEntryObj*>(d->right.port->kobj.get());
            uint64_t off = m.id == 3812 ? q.arg(4) : w64 ? q.arg64(7) : q.arg64(4);
            const bool copy = (m.id == 3812 ? q.arg(5) : w64 ? q.arg(9) : q.arg(6)) != 0;
            if (!me || off + size > me->size + 0ull) {
                Port* pp = d->right.port.get();
                fprintf(stderr, "[mig]   vm_map(id %u, pid %d) object %s/%s: off 0x%llx size 0x%x flags 0x%x mask 0x%x entry size 0x%x: unsupported\n",
                        m.id, tt.pid, pp->kobj ? pp->kobj->kind() : "-", pp->label.c_str(), (unsigned long long)off, size, flags, mask, me ? me->size : 0);
                simple(KERN_INVALID_ARGUMENT); break;
            }
            uint32_t delta = me->delta + (uint32_t)off;
            if (copy) {
                // vm_map_enter_mem_object(copy = TRUE): the target gets a copy-on-write copy of
                // the object, not the object itself. An eager copy into fresh anonymous memory
                // has the same visible semantics (later writes on either side stay private).
                copy_src = (const uint8_t*)me->host + delta;
                static const bool etrace = getenv("IOSUSER_MEMENTRY_TRACE") != nullptr;
                if (trace || etrace) fprintf(stderr, "[mig]   vm_map copy pid %d entry host %p hlen 0x%zx delta 0x%x off 0x%llx size 0x%x -> addr 0x%x flags 0x%x\n",
                        tt.pid, me->host, me->hlen, me->delta, (unsigned long long)off, size, addr, flags);
            } else {   // copy = FALSE: share the entry's host pages
                const uint32_t hp = tt.mem->host_page();
                uint32_t skip = delta & ~(hp - 1);   // whole host pages before the start
                uint32_t from = (flags & 1) ? 0x10000000 : ((addr - (delta - skip)) & ~(hp - 1));
                uint32_t len = ((delta - skip) + size + hp - 1) & ~(hp - 1);
                uint32_t a = tt.mem->map_shared((uint8_t*)me->host + skip, len, 3, from);
                uint32_t where = a ? a + (delta - skip) : 0;
                if (a && !(flags & 1) && where != addr) { tt.mem->unmap_shared(a, len); where = 0; }
                if (where) invalidate(tt, a, len, Inval::VmMap);
                Reply r(m); r.ndr(); r.u32(where ? 0 : KERN_NO_SPACE); if (w64) r.u64(abi64::out(*tt.mem, where)); else r.u32(where);
                rep = r.build();
                if (trace) fprintf(stderr, "[mig]   vm_map(entry +0x%llx, 0x%x, flags 0x%x) = 0x%x\n", (unsigned long long)off, size, flags, where);
                break;
            }
        }
        int err = 0;
        uint32_t where;
        if (flags & 1) {  // VM_FLAGS_ANYWHERE (honour the alignment mask)
            std::lock_guard<std::recursive_mutex> g(tt.mem->mu);
            uint32_t align = mask + 1 > mem::kPageSize ? mask + 1 : mem::kPageSize;
            uint32_t len = (size + mem::kPageMask) & ~mem::kPageMask;
            where = tt.mem->find_free(len + align, tt.mmap_hint);
            if (where) { where = (where + align - 1) & ~(align - 1); tt.mem->map(where, len, 3); }
            else err = 1;
        } else if (addr == 0) {  // fixed at page zero: refused like XNU (map minimum is above 0)
            where = 0;
            err = 1;
        } else if (!(flags & 0x4000)) {
            where = map_fixed_if_free(*this, tt, addr, size, err);
        } else {
            where = do_mmap(tt, addr, size, 3, 0x1012, -1, 0, err);
        }
        if (!err && where && copy_src) { tt.mem->write(where, copy_src, size); invalidate(tt, where, size, Inval::VmMap); }
        Reply r(m); r.ndr(); r.u32(err ? KERN_NO_SPACE : 0); if (w64) r.u64(abi64::out(*tt.mem, where)); else r.u32(where);
        rep = r.build();
        if (trace) fprintf(stderr, "[mig]   vm_map(0x%x, 0x%x, mask 0x%x, flags 0x%x) = 0x%x\n", addr, size, mask, flags, where);
        break;
    }
    case 3830:
    case 4818:      // mach_vm_purgable_control(address, control, inout state)
    case 104818: {  // iOS 6: u64 address
        const bool w = mid == 104818;
        uint64_t addr = w ? abi64::win(q.arg64(0)) : q.arg(0);
        uint32_t control = q.arg(w ? 2 : 1);
        if (control > 1) { simple(KERN_INVALID_ARGUMENT); break; }   // SET_STATE / GET_STATE
        if (!range_mapped(tt, addr, 1)) { simple(KERN_INVALID_ADDRESS); break; }
        // Nothing is ever purged, so the state stays VM_PURGABLE_NONVOLATILE (0), old and new.
        Reply r(m); r.ndr(); r.u32(0); r.u32(0);
        rep = r.build();
        break;
    }

    // ---- host / clock ----
    case 216:       // host_statistics(flavor, count) -> count, info[]
    case 219: {     // host_statistics64: HOST_VM_INFO64 (4) is 24 words in the iOS 6 SDK (96-byte struct)
        // xnu: a count below the flavor's (oldest) size is KERN_FAILURE, an unknown flavor KERN_INVALID_ARGUMENT.
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        uint32_t info[24] = {};
        uint32_t n = 0;
        const VmStats vs = vm_stats();
        if (mid == 216 && flavor == 1) {         // HOST_LOAD_INFO: avenrun[3], mach_factor[3] (LOAD_SCALE 1000)
            info[0] = 300; info[1] = 250; info[2] = 200; info[3] = 700; info[4] = 750; info[5] = 800; n = 6;
            if (cnt < n) n = 0;
        } else if (mid == 216 && flavor == 2) {  // HOST_VM_INFO: vm_statistics (REV0 12, REV1 14, REV2 15 words)
            info[0] = vs.free; info[1] = vs.active; info[2] = vs.inactive; info[3] = vs.wire;
            info[4] = 900000; info[5] = 0; info[6] = 12000; info[7] = 0;  // zero_fill, reactivations, pageins, pageouts
            info[8] = 1500000; info[9] = 60000; info[10] = 0; info[11] = 0; // faults, cow_faults, lookups, hits
            info[12] = 0; info[13] = 0; info[14] = vs.free / 14;            // purgeable_count, purges, speculative_count
            n = cnt >= 15 ? 15 : cnt >= 14 ? 14 : cnt >= 12 ? 12 : 0;
        } else if (mid == 216 && flavor == 3) {  // HOST_CPU_LOAD_INFO: user, system, idle, nice ticks
            cpu_ticks(info);
            n = cnt >= 4 ? 4 : 0;
        } else if (mid == 219 && flavor == 4) {  // HOST_VM_INFO64: u64 counters from word 4
            info[0] = vs.free; info[1] = vs.active; info[2] = vs.inactive; info[3] = vs.wire;
            const uint64_t c[9] = {900000, 0, 12000, 0, 1500000, 60000, 0, 0, 0};   // zero_fill .. hits, purges
            memcpy(&info[4], c, sizeof c);
            info[22] = 0; info[23] = vs.free / 14;   // purgeable_count, speculative_count
            n = cnt >= 24 ? 24 : 0;
        } else {
            simple(KERN_INVALID_ARGUMENT);
            break;
        }
        if (!n) { simple(KERN_FAILURE); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        rep = r.build();
        break;
    }
    case 200: {  // host_info(flavor, count) -> count, info[]
        uint32_t flavor = q.arg(0), cnt = q.arg(1);
        uint32_t info[16] = {};
        uint32_t n = 0;
        int32_t kr = 0;
        if (flavor == 1) {  // HOST_BASIC_INFO: 5-word old form below 12 words (xnu: < 5 is KERN_FAILURE)
            uint64_t mm = (uint64_t)profile::physmem_mb() << 20;
            const uint32_t nc = profile::ncpu();   // max_cpus, avail_cpus, physical/logical (+_max)
            const uint32_t ctype = profile::dev().arm64 ? 0x0100000cu : 12u;
            info[0] = nc; info[1] = nc; info[2] = (uint32_t)std::min<uint64_t>(mm, 0x7fffffffu); info[3] = ctype; info[4] = profile::dev().cpu_subtype; info[5] = 0;   // memory_size capped at 2 GB
            info[6] = nc; info[7] = nc; info[8] = nc; info[9] = nc; memcpy(&info[10], &mm, 8);
            if (cnt < 5) kr = KERN_FAILURE; else n = cnt >= 12 ? 12 : 5;
        } else if (flavor == 3) {  // HOST_SCHED_INFO
            info[0] = 10; info[1] = 10; n = 2;
            if (cnt < n) kr = KERN_FAILURE;
        } else if (flavor == 4) {  // HOST_RESOURCE_SIZES: task, thread, port, memory_region, memory_object
            info[0] = 0x300; info[1] = 0x200; info[2] = 0x70; info[3] = 0x60; info[4] = 0x60; n = 5;
            if (cnt < n) kr = KERN_FAILURE;
        } else if (flavor == 5) {  // HOST_PRIORITY_INFO
            info[0] = 31; info[1] = 0; info[2] = 31; info[3] = 0; info[4] = 63; info[5] = 63; info[6] = 64; info[7] = 127; n = 8;
            if (cnt < n) kr = KERN_FAILURE;
        } else if (flavor == 7 || flavor == 8) {  // HOST_SEMAPHORE_TRAPS, HOST_MACH_MSG_TRAP: capability flags, empty
            n = 0;
        } else if (flavor == 12) {  // HOST_PREFERRED_USER_ARCH: { cpu_type, cpu_subtype }
            info[0] = profile::dev().arm64 ? 0x0100000cu : 12u;
            info[1] = profile::dev().cpu_subtype;
            n = 2;
            if (cnt < n) kr = KERN_FAILURE;
        } else {
            kr = KERN_INVALID_ARGUMENT;
        }
        if (kr) { simple(kr); break; }
        Reply r(m); r.ndr(); r.u32(0); r.u32(n);
        for (uint32_t i = 0; i < n; i++) r.u32(info[i]);
        rep = r.build();
        break;
    }
    case 201: {  // host_kernel_version -> kernel_version (c_string[512])
        const auto &os = profile::os(); const auto &d = profile::dev();
        Reply r(m); r.ndr(); r.u32(0);
        r.cstr(std::string("Darwin Kernel Version ") + os.osrelease + ": ios-user (usermode); root:" + os.xnu + "/" + d.kernel_config);
        rep = r.build();
        break;
    }
    case 202: { Reply r(m); r.ndr(); r.u32(0); r.u32(tt.mem->is64 ? 0x4000 : mem::kPageSize); rep = r.build(); break; }   // host_page_size (16K: 64-bit task)
    case 204: {  // host_processor_info(flavor) -> processor_count, info[] (OOL), infoCnt: one record per CPU
        uint32_t flavor = q.arg(0);
        const uint32_t nc = profile::ncpu();
        std::vector<uint32_t> v;
        bool bad = false;
        for (uint32_t i = 0; i < nc && !bad; i++) {
            if (flavor == 1) {   // PROCESSOR_BASIC_INFO: cpu_type ARM/ARM64, subtype, running, slot i, master = cpu 0
                const uint32_t ctype = profile::dev().arm64 ? 0x0100000cu : 12u;
                for (uint32_t w : {ctype, profile::dev().cpu_subtype, 1u, i, i == 0 ? 1u : 0u}) v.push_back(w);
            } else if (flavor == 2) {   // PROCESSOR_CPU_LOAD_INFO: the wall-clock ticks, same for each CPU
                uint32_t t[4]; cpu_ticks(t); v.insert(v.end(), t, t + 4);
            } else bad = true;
        }
        if (bad) { simple(KERN_INVALID_ARGUMENT); break; }
        uint32_t cnt = (uint32_t)v.size();
        std::vector<uint8_t> bytes((uint8_t*)v.data(), (uint8_t*)v.data() + 4 * v.size());
        Reply r(m); r.ool(std::move(bytes)); r.ndr(); r.u32(nc); r.u32(cnt);
        rep = r.build();
        break;
    }
    case 205: { Reply r(m); r.port(send_right(io_main_port)); rep = r.build(); break; }  // host_get_io_main
    case 206: { Reply r(m); r.port(send_right(clock_port)); rep = r.build(); break; }    // host_get_clock_service
    case 228: simple(KERN_SUCCESS); break;                                               // host_set_multiuser_config_flags
    case 229: { Reply r(m); r.ndr(); r.u32(0); r.u32(0x80000000u); rep = r.build(); break; }  // host_get_multiuser_config_flags (single-user iPhone)
    case 230: { Reply r(m); r.ndr(); r.u32(0); r.u32(0); rep = r.build(); break; }            // host_check_multiuser_mode (0 = single-user)
    case 412: {  // host_get_special_port(node, which): xnu host.c; ids 1..3 are the kernel ports, 4..7 unset
        // NOTE: xnu requires the privileged host port; HostObj::priv is not enforced here because
        // mach_host_self() hands every task the unprivileged port.
        uint32_t which = q.arg(1);
        if (which == 0 || which > 20) { simple(KERN_INVALID_ARGUMENT); break; }   // HOST_SECURITY_PORT, > HOST_MAX_SPECIAL_PORT
        PortRef p = which == 1 ? host_port : which == 2 ? host_priv_port : which == 3 ? io_main_port : host_special()[which].port;
        Reply r(m); r.port(send_right(p)); rep = r.build();
        break;
    }
    case 413: {  // host_set_special_port(which, port): only 8..20 (above HOST_MAX_SPECIAL_KERNEL_PORT)
        uint32_t which = q.arg(0);
        Desc* d = q.desc(0);
        Right nr = d ? std::move(d->right) : Right{};
        if (which <= 7 || which > 20) { ipc.release(nr); simple(KERN_INVALID_ARGUMENT); break; }
        Right old = std::move(host_special()[which]);
        host_special()[which] = std::move(nr);
        ipc.release(old);
        simple(0);
        break;
    }
    case 414:  // host_set_exception_ports
        simple(0);
        break;
    case 222: {  // host_create_mach_voucher(recipes[]) -> voucher (iOS 8 libdispatch _voucher_init; MIG_BAD_ID kills it)
        Reply r(m); r.port(send_right(new_voucher(*this)));
        rep = r.build();
        break;
    }
    case 415: {  // host_get_exception_ports(mask): host handlers are not kept (414 is a no-op), so like xnu's realhost
        // with none: one null-port entry carrying the mask, as 3414. iOS 8 launchd asserts (brk) if the call fails.
        Reply r(m);
        for (int i = 0; i < 32; i++) r.port(Right{});
        r.ndr(); r.u32(1); r.u32(q.arg(0)); r.u32(1); r.u32(13);
        rep = r.build();
        break;
    }
    // One processor set (xnu: pset0). Its name port is the host port and its control port the host-priv
    // port, so processor_set_tasks arrives here like any host call. iPhone OS 1 crashreporterd walks
    // host_processor_sets -> host_processor_set_priv -> processor_set_tasks at start (to set every task's
    // exception ports) and exits 2 on the first failure, every 10 s under launchd's KeepAlive.
    case 419: {  // host_processor_sets -> processor_sets[] (OOL send rights to the set name ports)
        std::vector<Right> v;
        v.push_back(send_right(host_port));
        Reply r(m); r.ool_ports(std::move(v), PORT_SEND); r.ndr(); r.u32(1);
        rep = r.build();
        break;
    }
    case 420: {  // host_processor_set_priv(set_name) -> set
        if (Desc* d = q.desc(0)) ipc.release(d->right);
        Reply r(m); r.port(send_right(host_priv_port)); rep = r.build();
        break;
    }
    case 4005: {  // processor_set_tasks(set) -> task_list[] (OOL send rights): every live task
        std::vector<Right> v;
        for (auto& tp : tasks)
            if (tp && !tp->zombie && tp->self) v.push_back(send_right(tp->self));
        uint32_t cnt = (uint32_t)v.size();
        Reply r(m); r.ool_ports(std::move(v), PORT_SEND); r.ndr(); r.u32(cnt);
        rep = r.build();
        break;
    }
    case 217: {  // host_request_notification(type, send-once port)
        // XNU (osfmk/kern/host_notify.c) keeps the send-once right until the calendar changes. Dropping it here
        // made the kernel send MACH_NOTIFY_SEND_ONCE at once, which a waiter (iPhone OS 1 configd's power plug-in)
        // takes as the change, re-arms and asks again: a busy loop. The calendar never jumps here, so keep them.
        uint32_t type = q.arg(0);
        Desc* d = q.desc(0);
        Right nr = d ? std::move(d->right) : Right{};
        if (type != 0) { ipc.release(nr); simple(KERN_INVALID_ARGUMENT); break; }   // HOST_NOTIFY_CALENDAR_CHANGE only
        static std::mutex hn_mu;
        static std::vector<Right>* hn = new std::vector<Right>;   // never destroyed
        {
            std::lock_guard<std::mutex> g(hn_mu);
            // XNU drops a request when its port dies (host_notify_port_destroy): prune those, so the list only
            // holds live waiters (one per process that asked, as each re-asks only after a notification).
            for (auto it = hn->begin(); it != hn->end();) {
                if (!it->port || it->port->dead) { ipc.release(*it); it = hn->erase(it); }
                else ++it;
            }
            hn->push_back(std::move(nr));
        }
        simple(0);
        break;
    }
    case 1000: {  // clock_get_time -> mach_timespec
        struct timeval tv;
        gettimeofday(&tv, nullptr);
        Reply r(m); r.ndr(); r.u32(0); r.u32((uint32_t)tv.tv_sec); r.u32((uint32_t)tv.tv_usec * 1000);
        rep = r.build();
        break;
    }
    case 8000:    // task_restartable_ranges_register (iOS 13 libobjc _objc_init)
    case 8001:    // task_restartable_ranges_synchronize
    case 225:     // host_set_atm_diagnostic_flag
        simple(0);
        break;
    default:
        fprintf(stderr, "[mig] UNIMPLEMENTED kernel MIG id %d %s (%s port) -> MIG_BAD_ID\n", m.id, mig_name(m.id), m.dest.port->label.c_str());
        simple(MIG_BAD_ID);
    }
    if (rep && rep->dest) ipc.deliver(std::move(rep));
    else if (rep) ipc.destroy_message(std::move(rep));
    ipc.destroy_message(std::move(mp));
}

}  // namespace kern
