#include <algorithm>
// pthread support syscalls (bsdthread_*, thread_selfid, __semwait_signal, cancel state) and
// minimal signals (sigaction / sigprocmask stored; nothing is delivered yet).
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <memory>

#include "kern/kernel.h"
#include "profile/profile.h"
#include "kern/abi64.h"
#include "kern/sync.h"
#include "kern/yield.h"

namespace kern {
namespace {

constexpr uint32_t kStartCustom = 0x01000000;  // PTHREAD_START_CUSTOM

Ret sys_bsdthread_register(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    if (t.threadstart) return Ret::fail(EINVAL);   // already registered (P_LREGISTER)
    if (a[2] > 64 * 1024) return Ret::fail(EINVAL);  // MAX_PTHREAD_SIZE
    t.threadstart = a[0];
    t.wqthread = a[1];
    t.pthsize = a[2];
    if (profile::ios8plus()) {
        // libpthread-105 kext _bsdthread_register: a[3] = struct _pthread_registration_data {u64 version (in),
        // u64 dispatch_queue_offset (in), u32 main_qos (out)}, a[4] = its size (was targetconc_ptr). Returns the
        // feature set: iOS 8 libdispatch requires FINEPRIO (no legacy workqueue fallback: brk #1).
        if (a[3]) {
            uint8_t d[24] = {};
            uint32_t n = std::min<uint32_t>(a[4], sizeof d);
            if (!k.mem().read(a[3], d, n)) return Ret::fail(EINVAL);
            uint64_t off; memcpy(&off, d + 8, 8);
            t.dispatchqueue_offset = (uint32_t)off;
            // Main thread QoS unspecified -> the kernel imposes THREAD_QOS_LEGACY: pthread_qos_class_get_priority
            // = _pthread_priority_make_newest(QOS_CLASS_DEFAULT, 0, 0).
            uint32_t main_qos = 0x8ff;
            memcpy(d + 16, &main_qos, 4);
            if (!k.mem().write(a[3], d, n)) return Ret::fail(EINVAL);
        } else {
            t.targconc = a[4];
            t.dispatchqueue_offset = a[5];
        }
        t.wq_fineprio = true;
        if (k.trace) fprintf(stderr, "[thr] bsdthread_register(threadstart 0x%x, wqthread 0x%x, pthsize %u) iOS 8\n", a[0], a[1], a[2]);
        // DISPATCHFUNC | FINEPRIO | BSDTHREADCTL | SETSELF | QOS_MAINTENANCE | QOS_DEFAULT (PTHREAD_FEATURE_SUPPORTED)
        // iOS 13 libdispatch also uses PTHREAD_FEATURE_KEVENT_WORKQ (0x40) | PTHREAD_FEATURE_WORKLOOP (0x80).
        return Ret::ok(atoi(profile::os().version) >= 13 ? 0x400000dfu : 0x4000001fu);
    }
    t.targconc = a[4];
    t.dispatchqueue_offset = a[5];
    if (k.trace) fprintf(stderr, "[thr] bsdthread_register(threadstart 0x%x, wqthread 0x%x, pthsize %u)\n", a[0], a[1], a[2]);
    return Ret::ok(0);
}

// bsdthread_create(func, func_arg, stack, pthread, flags) -> pthread
// The new thread enters the registered threadstart (libSystem's thread_start) with
// r0 = pthread, r1 = kernel thread port, r2 = func, r3 = arg, r4 = stack size, r5 = flags, sp = stack top.
Ret sys_bsdthread_create(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    uint32_t func = a[0], arg = a[1], stack = a[2], pthread = a[3], flags = a[4];
    if (!t.threadstart) return Ret::fail(EINVAL);
    uint32_t th_stack, th_pthread, stacksize = 0;
    if (flags & kStartCustom) {
        th_stack = stack;
        th_pthread = pthread;
        stacksize = stack;   // xnu passes user_stack as the stack size in custom mode too
    } else {
        stacksize = stack;
        const uint32_t pg = t.mem->is64 ? 0x4000 : mem::kPageSize;   // vm_map_page_size: 16K for a 64-bit task
        uint32_t pth = (t.pthsize + pg - 1) & ~(pg - 1);
        uint32_t guard = pg;
        int err;
        uint32_t base = k.do_mmap(0, guard + stacksize + pth, 3, 0x1002, -1, 0, err);
        if (err) return Ret::fail(ENOMEM);
        t.mem->protect(base, guard, 0);
        th_stack = base + guard + stacksize;
        th_pthread = th_stack;
    }
    uint32_t entry = t.threadstart;
    const uint64_t arg64 = k.cpu().is64() ? k.cpu().xreg(1) : arg;   // 64-bit task: the whole func_arg (any value)
    auto kport = std::make_shared<uint32_t>(0);
    // Os::new_thread_first: wait (after ipc.mu is released) until the new thread first blocks, yields or exits.
    std::shared_ptr<yield::FirstRun> fr = profile::os().new_thread_first ? std::make_shared<yield::FirstRun>() : nullptr;
    struct FirstRunWait {
        std::shared_ptr<yield::FirstRun>& f;
        ~FirstRunWait() {
            if (!f) return;
            yield::block_begin();
            {
                std::unique_lock<std::mutex> lk(f->mu);
                f->cv.wait_for(lk, std::chrono::milliseconds(10), [&] { return f->done; });   // one quantum at most
            }
            yield::block_end();
        }
    } first_run_wait{fr};
    std::lock_guard<std::mutex> g(k.ipc.mu);
    mem::GuestMem* tmem = t.mem;
    Thread* nt = k.create_thread(t, true, [&k, fr, tmem, th_pthread, th_stack, kport, func, arg, arg64, stacksize, flags, entry](cpu::Cpu& c) {
        { std::lock_guard<std::mutex> lk(k.ipc.mu); }
        if (fr) yield::t_first_run = fr;   // runs on the new host thread
        if (c.is64()) {   // A64 thread_start(pthread, kport, func, arg, stacksize, flags) (kern/abi64.h)
            const bool ios13 = atoi(profile::os().version) >= 13;
            if (ios13) {
                c.set_tls(th_pthread + 0xe0);
                uint64_t kp = *kport;
                tmem->write(th_pthread + 0xf8, &kp, 8);   // tsd[3] = mach thread port
            }
            c.set_xreg(0, abi64::va(th_pthread));
            c.set_xreg(1, *kport);
            c.set_xreg(2, abi64::va_or_null(func));
            c.set_xreg(3, arg64);
            c.set_xreg(4, stacksize);
            c.set_xreg(5, flags | (ios13 ? 0x10000000u : 0u));   // PTHREAD_START_TSD_BASE_SET
            c.set_xreg(31, abi64::va((flags & kStartCustom) ? th_stack : (th_stack - 0x40)));
            c.set_xreg(32, abi64::va(entry));
            return;
        }
        c.set_reg(0, th_pthread);
        c.set_reg(1, *kport);
        c.set_reg(2, func);
        c.set_reg(3, arg);
        c.set_reg(4, stacksize);
        c.set_reg(5, flags);
        c.set_reg(13, th_stack);
        c.set_reg(15, entry & ~1u);
        c.set_cpsr(0x10 | ((entry & 1) ? 0x20 : 0));
    });
    if (getenv("IOSUSER_STK_TRACE")) fprintf(stderr, "[stk] %d create tid %llu flags 0x%x stack 0x%x size 0x%x pthread 0x%x\n", t.pid, (unsigned long long)nt->tid, flags, th_stack, stacksize, th_pthread);
    if (!(flags & kStartCustom)) { nt->stk_lo = th_stack - stacksize - mem::kPageSize; nt->stk_hi = th_stack + ((t.pthsize + mem::kPageMask) & ~mem::kPageMask); }
    nt->port->srights++;
    *kport = k.ipc.insert(t, ipc::Right{nt->port, ipc::PORT_SEND});
    if (k.trace)
        fprintf(stderr, "[thr] bsdthread_create(func 0x%x, arg 0x%x, stack 0x%x, flags 0x%x) -> tid %llu pthread 0x%x port 0x%x\n", func, arg,
                th_stack, flags, (unsigned long long)nt->tid, th_pthread, *kport);
    return Ret::ok(th_pthread);
}

// bsdthread_terminate(stackaddr, freesize, kport, sem)
Ret sys_bsdthread_terminate(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    // xnu order: free the stack first, then wake the joiner. The joiner may free or reuse the
    // memory around the stack as soon as the semaphore is signalled.
    if (a[1]) { k.check_stack_unmap(t, a[0], a[1], "bsdthread_terminate"); t.mem->unmap(a[0], a[1]); }
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    if (a[3]) {
        ipc::Entry* e = t.space.find(a[3]);
        if (e && e->port)
            if (auto* s = dynamic_cast<Semaphore*>(e->port->kobj.get())) { s->count++; k.ipc.cv.notify_key(s); }
    }
    if (a[2]) k.ipc.mod_refs(t, a[2], ipc::RIGHT_SEND, -1);
    lk.unlock();
    if (k.trace) fprintf(stderr, "[thr] bsdthread_terminate tid %llu\n", (unsigned long long)k.thread().tid);
    k.thread().terminate = true;
    k.cpu().halt();
    return Ret::none();
}

Ret sys_thread_selfid(Kernel& k, const uint32_t*) { return Ret::ok64((int64_t)k.thread().tid); }

// __semwait_signal(cond_sem, mutex_sem, timeout, relative, int64 tv_sec, int32 tv_nsec)
Ret sys_semwait_signal(Kernel& k, const uint32_t* a) {
    int64_t sec = (int64_t)((uint64_t)a[4] | ((uint64_t)a[5] << 32));
    int e = semwait_signal(k, a[0], a[1], a[2] != 0, a[3] != 0, sec, (int32_t)a[6]);
    return e ? Ret::fail(e) : Ret::ok(0);
}

Ret sys_pthread_canceled(Kernel&, const uint32_t* a) {
    if (a[0] == 1 || a[0] == 2) return Ret::ok(0);  // enable / disable cancel
    return Ret::fail(EINVAL);                       // query (0 or other): not canceled
}

Ret sys_zero(Kernel&, const uint32_t*) { return Ret::ok(0); }

// sigaction(sig, const struct __sigaction* act {handler, tramp, mask, flags}, struct sigaction* oact {handler, mask, flags})
Ret sys_sigaction(Kernel& k, const uint32_t* a) {
    uint32_t sig = a[0];
    if (sig == 0 || sig >= 32 || sig == 9 || sig == 17) return Ret::fail(EINVAL);  // not SIGKILL / SIGSTOP
    std::lock_guard<std::mutex> g(k.ipc.mu);
    SigAction& s = k.task().sig[sig];
    // LP64: __sigaction {u64 handler, u64 tramp, u32 mask, i32 flags} (24 bytes), sigaction {u64 handler, u32 mask,
    // i32 flags} (16). Handler/tramp are kept as window offsets (abi64::va gives the address back).
    const bool lp = k.mem().is64;
    if (a[2]) {
        if (lp) {
            uint32_t o[4] = {s.handler, (s.handler > 1) ? 1u : 0u, s.mask, s.flags};
            k.mem().write(a[2], o, 16);
        } else {
            uint32_t o[3] = {s.handler, s.mask, s.flags};
            k.mem().write(a[2], o, 12);
        }
    }
    if (a[1]) {
        uint32_t n[6];
        if (!k.mem().read(a[1], n, lp ? 24 : 16)) return Ret::fail(EFAULT);
        if (lp) { n[0] = (uint32_t)abi64::win(n[0] | (uint64_t)n[1] << 32); n[1] = (uint32_t)abi64::win(n[2] | (uint64_t)n[3] << 32); n[2] = n[4]; n[3] = n[5]; }
        s.handler = n[0]; s.tramp = n[1]; s.mask = n[2]; s.flags = n[3];
        // Setting an ignored disposition (SIG_IGN, or SIG_DFL on a default-ignored signal) discards a pending
        // instance (xnu sigaction: SIGCONT excepted since it still continues). SIGCHLD/URG/IO/WINCH default to ignore.
        bool dfl_ign = sig == 20 || sig == 16 || sig == 23 || sig == 28;
        if (sig != 19 && (n[0] == 1 || (n[0] == 0 && dfl_ign))) {
            const uint32_t bit = 1u << (sig - 1);
            k.task().sigpending &= ~bit;
            for (Thread* t : k.task().threads) t->sigpend_thr &= ~bit;
        }
    }
    return Ret::ok(0);
}

// sigprocmask / __pthread_sigmask(how, const sigset_t* set, sigset_t* oset): per thread.
Ret sys_sigprocmask(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    if (a[2]) k.mem().w32(a[2], th.sigmask);
    if (a[1]) {
        uint32_t set = k.mem().r32(a[1]);
        switch (a[0]) {
        case 1: th.sigmask |= set; break;   // SIG_BLOCK
        case 2: th.sigmask &= ~set; break;  // SIG_UNBLOCK
        case 3: th.sigmask = set; break;    // SIG_SETMASK
        default: return Ret::fail(EINVAL);
        }
        th.sigmask &= ~((1u << 8) | (1u << 16));  // SIGKILL (9), SIGSTOP (17): bit = sig - 1
        // Unblocking a pending signal: make the syscall exit deliver it.
        std::lock_guard<std::mutex> g(k.ipc.mu);
        if ((k.task().sigpending | th.sigpend_thr) & ~th.sigmask) th.kicked = true;
    }
    return Ret::ok(0);
}

}  // namespace

void register_bsd_thread(SyscallTable& t) {
    t.bsd[46] = sys_sigaction;
    t.bsd[48] = sys_sigprocmask;
    t.bsd[329] = sys_sigprocmask;  // __pthread_sigmask
    t.bsd[331] = sys_zero;         // __disable_threadsignal
    t.bsd[332] = sys_zero;         // __pthread_markcancel
    t.bsd[333] = sys_pthread_canceled;
    t.bsd[334] = sys_semwait_signal;
    t.bsd[423] = sys_semwait_signal;  // __semwait_signal_nocancel
    t.bsd[360] = sys_bsdthread_create;
    t.bsd[361] = sys_bsdthread_terminate;
    t.bsd[366] = sys_bsdthread_register;
    t.bsd[372] = sys_thread_selfid;
}

}  // namespace kern
