// Dual-mapped (RX + RW alias) code memory for dynarmic, selected with IOS_USER_DUAL_MAP.
// iOS 26+/TXM: no MAP_JIT. The RX region must be "prepared" by an attached debugger
// (brk #0xf00d handshake, see tools/ios-jit-probe/jit26.py) BEFORE it is detached.
// macOS: test mode, MAP_JIT region + vm_remap RW alias, so the split-pointer path is exercised here.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <string>
#include <vector>
#include <cerrno>
#include <cstdarg>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/machine.h>
#include <atomic>
#include <os/proc.h>
#include <sys/mman.h>
#include <TargetConditionals.h>

#include <pthread.h>
#include <sys/sysctl.h>
#include <unistd.h>

// ---- Code-write modes ----
// dual (default): RX view + RW alias, always writable. Chips before A15, and iOS 26+ (the debugger prepares the RX view).
// flip (A15+ chips, TXM/SPTM, before iOS 26; TrollStore, jailbreak and sideloaded builds): DolphiniOS's way on iOS. One plain mapping (rw == rx);
//   every page is RX except while a thread writes it. There the RX + RW-alias dual map dies at the first call into the
//   pool (iPhone 15 Pro Max, iOS 17.0, 2026-12-12): a page writable through one mapping and executable through another.
//   A code write inside oaknut::JitWriteScope (oaknut_jit_write_begin/end) faults; flip_fault makes that page RW and
//   records it; when the thread's outermost scope ends its pages go back to RX (mprotect, allowed with CS_DEBUGGED).
//   A thread that runs into a page while it is RW faults too and waits until it is RX again.
// mapjit (PURPLISH_JIT_MODE=mapjit only): one MAP_JIT region, per-thread RW/RX switch like JavaScriptCore.
// PURPLISH_JIT_MODE=dual|flip|mapjit overrides the choice (macOS: flip and mapjit are test modes for those paths).
#include <sched.h>
#include <signal.h>
#include <sys/ucontext.h>
namespace {
enum : int { kWxDual = 0, kWxMapJit = 1, kWxFlip = 2 };
int g_wx = kWxDual;
thread_local int t_jit_depth = 0;
#if TARGET_OS_IPHONE
// The per-thread switch libpthread uses (pthread_jit_write_with_callback_np): commpage byte 0x10c says which
// register (1 APRR, 2/3 SPRR; anything else: not supported here), 0x110 / 0x118 hold its RW / RX values.
constexpr uint64_t kCommJitKind = 0xFFFFFC10CULL, kCommJitRW = 0xFFFFFC110ULL, kCommJitRX = 0xFFFFFC118ULL;
uint8_t g_jit_kind = 0;
uint8_t comm_jit_kind() { return *reinterpret_cast<volatile uint8_t*>(kCommJitKind); }
inline void jit_thread_rw(bool rw) {
    const uint64_t v = *reinterpret_cast<volatile uint64_t*>(rw ? kCommJitRW : kCommJitRX);
    if (g_jit_kind == 1) __asm__ volatile("dmb ishst\n msr S3_4_C15_C2_7, %0\n isb" ::"r"(v) : "memory");
    else __asm__ volatile("dmb ishst\n msr S3_6_C15_C1_5, %0\n isb" ::"r"(v) : "memory");
}
#else
inline void jit_thread_rw(bool rw) { pthread_jit_write_protect_np(rw ? 0 : 1); }
#endif

// ---- flip mode state ----
constexpr size_t kFlipPg = 0x4000;
char* g_flip_base = nullptr;
size_t g_flip_size = 0;
std::atomic<uint16_t>* g_flip_writers = nullptr;   // per page: threads that made it RW and are still in their scope
std::atomic<int> g_flip_lock{0};                   // page state changes (writers count + mprotect) are one step
constexpr uint32_t kFlipList = 256;
struct FlipList { uint32_t n; uint32_t pg[kFlipList]; };
thread_local FlipList t_flip;                       // pages this thread made RW in its current scope
thread_local uint32_t t_flip_spins = 0;             // instruction faults in a row on a page nobody writes
struct sigaction g_flip_old_bus, g_flip_old_segv;
std::atomic<unsigned long long> g_flip_rw{0}, g_flip_waits{0};
void flip_lock() { while (g_flip_lock.exchange(1, std::memory_order_acquire)) {} }
void flip_unlock() { g_flip_lock.store(0, std::memory_order_release); }
// Under flip_lock: this thread's pages back to RX where it was the last writer.
void flip_release_locked() {
    for (uint32_t i = 0; i < t_flip.n; i++) {
        const uint32_t p = t_flip.pg[i];
        if (g_flip_writers[p].fetch_sub(1, std::memory_order_acq_rel) == 1)
            mprotect(g_flip_base + (size_t)p * kFlipPg, kFlipPg, PROT_READ | PROT_EXEC);
    }
    t_flip.n = 0;
}
void flip_release() {
    if (!t_flip.n) return;
    flip_lock();
    flip_release_locked();
    flip_unlock();
}
void flip_chain(int sig, siginfo_t* si, void* ctx) {
    const struct sigaction& o = sig == SIGBUS ? g_flip_old_bus : g_flip_old_segv;
    if ((o.sa_flags & SA_SIGINFO) && o.sa_sigaction) { o.sa_sigaction(sig, si, ctx); return; }
    if (o.sa_handler != SIG_DFL && o.sa_handler != SIG_IGN && o.sa_handler) { o.sa_handler(sig); return; }
    struct sigaction d = {};
    d.sa_handler = SIG_DFL;
    sigaction(sig, &d, nullptr);   // returning re-runs the faulting instruction: the default crash
}
// A fault flip mode handles (page made RW for a writer, or waited for): true. Else the caller's crash path.
bool flip_handle(siginfo_t* si, void* ctx) {
    const uint64_t far = (uint64_t)si->si_addr, base = (uint64_t)g_flip_base;
    if (g_wx == kWxFlip && far >= base && far < base + g_flip_size) {
        const uint32_t p = (uint32_t)((far - base) / kFlipPg);
        const uint32_t esr = ((ucontext_t*)ctx)->uc_mcontext->__es.__esr, ec = esr >> 26;
        const bool data = ec == 0x24 || ec == 0x25, write = data && (esr & (1u << 6)), fetch = ec == 0x20 || ec == 0x21;
        if (write && t_jit_depth > 0) {
            // A store that crosses into the next page (an 8-byte literal at a 4-byte-aligned end of page) reports the
            // first page's address every time: that page and the next one turn RW together.
            const uint32_t last = (far & (kFlipPg - 1)) >= kFlipPg - 64 && (size_t)(p + 1) * kFlipPg < g_flip_size ? p + 1 : p;
            flip_lock();
            if (t_flip.n + 2 > kFlipList) flip_release_locked();   // full: earlier pages back to RX (re-fault if written again)
            int r = 0;
            for (uint32_t q = p; q <= last; q++) {
                bool mine = false;
                for (uint32_t i = 0; i < t_flip.n && !mine; i++) mine = t_flip.pg[i] == q;
                if (!mine) {
                    t_flip.pg[t_flip.n++] = q;
                    g_flip_writers[q].fetch_add(1, std::memory_order_acq_rel);
                }
                r |= mprotect(g_flip_base + (size_t)q * kFlipPg, kFlipPg, PROT_READ | PROT_WRITE);
            }
            flip_unlock();
            g_flip_rw.fetch_add(1, std::memory_order_relaxed);
            if (r == 0) return true;
        } else if (fetch || (data && !write)) {
            // Ran into a page another thread is writing: wait until it is RX again, then run it. A page that keeps
            // faulting with no writer does not run code at all: crash (bounded spin).
            if (g_flip_writers[p].load(std::memory_order_acquire)) {
                g_flip_waits.fetch_add(1, std::memory_order_relaxed);
                while (g_flip_writers[p].load(std::memory_order_acquire)) sched_yield();
                t_flip_spins = 0;
                return true;
            }
            if (++t_flip_spins < 2000) { sched_yield(); return true; }   // lost a race with the flip back to RX
            t_flip_spins = 0;
        }
    }
    return false;
}
void flip_fault(int sig, siginfo_t* si, void* ctx) {
    if (!flip_handle(si, ctx)) flip_chain(sig, si, ctx);
}
void flip_install() {
    struct sigaction sa = {};
    sa.sa_sigaction = flip_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &g_flip_old_bus);
    sigaction(SIGSEGV, &sa, &g_flip_old_segv);
}
}  // namespace

extern "C" void oaknut_jit_write_begin(void) {
    if (g_wx == kWxDual) return;
    if (t_jit_depth++ == 0) {
        if (g_wx == kWxMapJit) jit_thread_rw(true);
        else t_flip.n = 0;   // also makes the thread's TLS exist before the fault handler touches it
    }
}
extern "C" void oaknut_jit_write_end(void) {
    if (g_wx == kWxDual || t_jit_depth <= 0 || --t_jit_depth) return;
    if (g_wx == kWxMapJit) jit_thread_rw(false);
    else flip_release();
}
extern "C" int oaknut_jit_write_depth(void) { return t_jit_depth; }
extern "C" void oaknut_jit_write_restore(int depth) {
    if (g_wx == kWxDual || t_jit_depth == depth) return;
    const bool was = t_jit_depth > 0, now = depth > 0;
    t_jit_depth = depth;
    if (was == now) return;
    if (g_wx == kWxMapJit) jit_thread_rw(now);
    else if (!now) flip_release();
}
extern "C" const char* purplish_jit_mode(void) {
    return g_wx == kWxMapJit ? "MAP_JIT (per-thread RW/RX)" : g_wx == kWxFlip ? "flip (one mapping, pages RW only while written)"
                                                                             : "dual map (RX + RW alias)";
}
// Why that mode (chip, OS, switch kind, mmap result): set at pool setup, which runs at image init before run.log exists.
static char g_mode_why[200] = "pool not set up";
extern "C" const char* purplish_jit_mode_reason(void) { return g_mode_why; }
// Start-up step trail: one line appended to <home>/Documents/stage.log (apprt/ios/main.mm stage()) before each risky
// JIT step, written straight to the file so a launch iOS kills outright still shows how far it got (next launch logs it).
static void jit_step(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void jit_step(const char* fmt, ...) {
    // macOS (tests): only with PURPLISH_STAGE_LOG=<file>.
    const char* sp = getenv("PURPLISH_STAGE_LOG");
    const char* h = getenv("HOME");
#if !TARGET_OS_IPHONE
    if (!sp) return;
#endif
    if (!sp && !h) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    char path[1024];
    if (sp) strlcpy(path, sp, sizeof path);
    else snprintf(path, sizeof path, "%s/Documents/stage.log", h);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, line, (size_t)n); close(fd); }
}

#if TARGET_OS_IPHONE
extern "C" __attribute__((noinline, naked)) void* purplish_jit_prepare(void* addr, size_t len) {
    __asm__ volatile("mov x16, #1\n brk #0xf00d\n ret\n");
}
// A debugger is attached (P_TRACED). Without one, brk #0xf00d would kill the process with SIGTRAP.
static bool jit_traced() {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc kp;
    size_t n = sizeof kp;
    return sysctl(mib, 4, &kp, &n, nullptr, 0) == 0 && (kp.kp_proc.p_flag & P_TRACED);
}
extern "C" int csops(pid_t pid, unsigned int ops, void* useraddr, size_t usersize);
// JIT already granted with no debugger attached now (e.g. LiveContainer launched with JIT, or StikDebug
// enabled it and detached): CS_DEBUGGED is set, the OS is pre-TXM-JIT (< 26), and a MAP_JIT RWX mapping
// works. Then plain RX + RW alias regions need no brk prepare. iOS 26+ (TXM) always needs the debugger.
// The probe only maps and unmaps; it never executes, so it cannot crash.
extern "C" bool purplish_jit_granted(void) {
    // Only a grant is cached: CS_DEBUGGED can appear later (self-JIT helper, TrollStore "Open with JIT").
    static bool cached = false;
    if (cached) return true;
#if TARGET_OS_SIMULATOR
    // iOS Simulator (UI testing): a macOS process, RX + RW-alias JIT memory needs no grant.
    return cached = true;
#endif
    uint32_t f = 0;
    if (csops(getpid(), 0 /* CS_OPS_STATUS */, &f, sizeof f) != 0 || !(f & 0x10000000u /* CS_DEBUGGED */)) return false;
    char v[32] = {}; size_t vn = sizeof v - 1;
    if (sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26) return false;
    // Pre-iOS 26, CS_DEBUGGED alone lets the pool run code: the RX + RW-alias dual map before TXM, a single-mapping pool
    // (flip / MAP_JIT) on TXM chips (Pool::setup). No MAP_JIT probe here: iOS allows one MAP_JIT region per process, the pool needs it.
    cached = true;
    fprintf(stderr, "[jit] JIT already granted (CS_DEBUGGED, iOS %s): no debugger needed\n", v);
    return true;
}
#endif

// Block links left to the dispatcher because the target was out of branch range (dynarmic, address_space.cpp).
extern "C" unsigned long long dynarmic_jit_far_links();
extern "C" unsigned long long dynarmic_jit_tail_waste();   // bytes left unused at chunk ends (cumulative)
// Live use by kind and pool-pressure events (dynarmic address_space.cpp).
extern "C" void dynarmic_jit_space_stats(size_t* sc_bytes, size_t* task_bytes, size_t* task_spaces, size_t* tails);
extern "C" void dynarmic_jit_space_stats64(size_t* sc, size_t* task, size_t* ntask, size_t* thr, size_t* nthr);
extern "C" void dynarmic_jit_pressure_stats(unsigned long long* reclaims, unsigned long long* reclaimed_bytes,
                                            unsigned long long* alloc_failures, unsigned long long* small_chunks,
                                            unsigned long long* bails);

namespace {

constexpr uintptr_t kBlessLimit = 0x1000000000;   // 64 GB: what a 9-hex-digit bless address reaches

// One dual-mapped region (RX + RW alias) of `size` bytes.
bool map_region(size_t size, void** rx, void** rw) {
#if TARGET_OS_IPHONE
    const bool traced = jit_traced();
    if (!traced && !purplish_jit_granted()) {
        // No debugger to prepare the region: refuse (callers get no JIT memory, CodeBlock throws
        // bad_alloc) instead of dying on the brk.
        static bool said = false;
        if (!said) { said = true; fprintf(stderr, "[jit] no debugger attached: cannot prepare JIT memory\n"); }
        return false;
    }
    // Only iOS 26+ (TXM) needs the debugger to prepare the region. Before that CS_DEBUGGED is enough, and the brk
    // would kill us under a debugger that does not speak the protocol (self-JIT helper, TrollStore "Open with JIT").
    static const bool txm = [] { char v[32] = {}; size_t vn = sizeof v - 1;
                                 return sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26; }();
    void* x = MAP_FAILED;
    if (traced && txm) {
        // StikJIT up to a9ccad9 (built-in helper; the StikDebug app too) blesses with 9 hex address digits: a region
        // at or above 64 GB is blessed at the wrong address and never runs code (iOS 27, 1 GB pool at 0x7000000000:
        // the pool check hung). Ask for a place below 64 GB; keep one only if it ends there.
        for (uintptr_t hint = 0x200000000; !(x != MAP_FAILED) && hint + size <= kBlessLimit; hint += 0x40000000) {
            void* p = mmap((void*)hint, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (p == MAP_FAILED) continue;
            if ((uintptr_t)p + size <= kBlessLimit) { x = p; break; }
            munmap(p, size);
        }
        if (x == MAP_FAILED) fprintf(stderr, "[jit] no %zu MB hole below 64 GB: a 9-digit bless will miss the pool\n", size >> 20);
    }
    if (x == MAP_FAILED) x = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (x == MAP_FAILED) return false;
    if (traced && txm) purplish_jit_prepare(x, size);
    vm_address_t w = 0;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &w, size, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t)x, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "[jit] vm_remap failed %d\n", kr); munmap(x, size); return false; }
    if (mprotect((void*)w, size, PROT_READ | PROT_WRITE) != 0) {
        perror("[jit] mprotect rw alias"); munmap((void*)w, size); munmap(x, size); return false;
    }
    *rx = x;
    *rw = (void*)w;
    return true;
#else
    // macOS test mode: one memory entry mapped twice (RW and RX).
    memory_object_size_t s = size;
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &s, 0,
        VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | MAP_MEM_NAMED_CREATE, &port, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "[jit] memory entry failed %d\n", kr); return false; }
    vm_address_t w = 0, x = 0;
    kr = vm_map(mach_task_self(), &w, size, 0, VM_FLAGS_ANYWHERE, port, 0, FALSE,
                VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    if (kr == KERN_SUCCESS)
        kr = vm_map(mach_task_self(), &x, size, 0, VM_FLAGS_ANYWHERE, port, 0, FALSE,
                    VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, VM_INHERIT_NONE);
    mach_port_deallocate(mach_task_self(), port);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "[jit] vm_map failed %d\n", kr); if (w) munmap((void*)w, size); return false; }
    *rx = (void*)x;
    *rw = (void*)w;
    return true;
#endif
}

// Crash safety for the single-mapping modes: <home>/Documents/jitmode.trying names the mode whose pool check is
// running (purplish_jit_pool_verify); a launch killed there leaves it, and the next launch moves it to jitmode.died.
// A mode listed in jitmode.died is not picked again (delete the file to retry it).
std::string jitmode_file(const char* name) {
    const char* h = getenv("HOME");
    return std::string(h ? h : ".") + "/Documents/" + name;
}
std::string read_file(const std::string& path) {
    std::string r;
    if (FILE* f = fopen(path.c_str(), "r")) { char b[256]; size_t n; while ((n = fread(b, 1, sizeof b, f))) r.append(b, n); fclose(f); }
    return r;
}
void mode_died(const char* m) {
    if (FILE* f = fopen(jitmode_file("jitmode.died").c_str(), "a")) { fprintf(f, "%s\n", m); fclose(f); }
}
const char* mode_name(int m) { return m == kWxFlip ? "flip" : m == kWxMapJit ? "mapjit" : "dual"; }

// Pick the pool's code-write mode (see "Code-write modes" above). Flip is automatic on TXM chips before iOS 26 in every
// iOS build; MAP_JIT only in builds configured with IOS_USER_MAPJIT_AUTO (the TrollStore / jailbreak core).
int pick_mode() {
    const char* e = getenv("PURPLISH_JIT_MODE");
    auto why = [](int r, const char* fmt, auto... a) { snprintf(g_mode_why, sizeof g_mode_why, fmt, a...); return r; };
    if (e && !strcmp(e, "dual")) return why(kWxDual, "PURPLISH_JIT_MODE=dual");
    const std::string trying = read_file(jitmode_file("jitmode.trying"));
    if (!trying.empty()) {
        std::string m = trying.substr(0, trying.find('\n'));
        mode_died(m.c_str());
        remove(jitmode_file("jitmode.trying").c_str());
        fprintf(stderr, "[jit] %s mode died in its pool check on an earlier launch\n", m.c_str());
    }
    const std::string died = read_file(jitmode_file("jitmode.died"));
    auto dead = [&](int m) { return died.find(std::string(mode_name(m)) + "\n") != std::string::npos; };
    char v[32] = {}; size_t vn = sizeof v - 1;
    sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0);
    uint32_t fam = 0; size_t fn = sizeof fam;
    sysctlbyname("hw.cpufamily", &fam, &fn, nullptr, 0);
    if (e && !strcmp(e, "flip")) return why(kWxFlip, "PURPLISH_JIT_MODE=flip (iOS %s, cpufamily %#x)", v, fam);
    bool switch_ok = false;
#if TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
    jit_step("jit: reading the per-thread JIT switch (commpage)");
    g_jit_kind = comm_jit_kind();
    const uint64_t vrw = *reinterpret_cast<volatile uint64_t*>(kCommJitRW), vrx = *reinterpret_cast<volatile uint64_t*>(kCommJitRX);
    switch_ok = g_jit_kind >= 1 && g_jit_kind <= 3 && vrw && vrx && vrw != vrx;
#else
    switch_ok = !TARGET_OS_IPHONE;   // macOS: pthread_jit_write_protect_np
#endif
    if (e && !strcmp(e, "mapjit"))
        return switch_ok ? why(kWxMapJit, "PURPLISH_JIT_MODE=mapjit (iOS %s, cpufamily %#x)", v, fam)
                         : why(kWxDual, "PURPLISH_JIT_MODE=mapjit, but no known per-thread JIT switch");
#if TARGET_OS_IPHONE && !TARGET_OS_SIMULATOR
    if (atoi(v) >= 26) return why(kWxDual, "iOS %s: TXM debugger path", v);
    switch (fam) {   // chips before A15 have no TXM/SPTM: the dual map runs code there
    case CPUFAMILY_ARM_SWIFT: case CPUFAMILY_ARM_CYCLONE: case CPUFAMILY_ARM_TYPHOON: case CPUFAMILY_ARM_TWISTER:
    case CPUFAMILY_ARM_HURRICANE: case CPUFAMILY_ARM_MONSOON_MISTRAL: case CPUFAMILY_ARM_VORTEX_TEMPEST:
    case CPUFAMILY_ARM_LIGHTNING_THUNDER: case CPUFAMILY_ARM_FIRESTORM_ICESTORM:
        return why(kWxDual, "iOS %s, cpufamily %#x: chip before TXM", v, fam);
    default: break;
    }
    // TXM chip before iOS 26: flip (DolphiniOS's way; needs only CS_DEBUGGED, so sideloaded builds with StikDebug
    // too), then MAP_JIT (TrollStore / jailbreak core only: needs dynamic-codesigning), then the dual map, skipping
    // modes that died here.
    if (!dead(kWxFlip)) return why(kWxFlip, "iOS %s, cpufamily %#x: TXM chip", v, fam);
#ifndef PURPLISH_MAPJIT_AUTO
    switch_ok = false;
#endif
    if (!dead(kWxMapJit) && switch_ok) return why(kWxMapJit, "iOS %s, cpufamily %#x: TXM chip, flip died here before", v, fam);
    return why(kWxDual, "iOS %s, cpufamily %#x: TXM chip, flip and MAP_JIT died here before", v, fam);
#else
    (void)dead;
    return why(kWxDual, "default");
#endif
}

// One plain mapping for flip mode: RX, pages turn RW only while written (flip_fault).
bool map_flip_region(size_t size, void** rx, void** rw) {
#if TARGET_OS_IPHONE
    if (!jit_traced() && !purplish_jit_granted()) return false;
#endif
    void* p = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) { fprintf(stderr, "[jit] flip pool of %zu MB: %s\n", size >> 20, strerror(errno)); return false; }
    *rx = *rw = p;
    return true;
}

// One MAP_JIT region, readable, writable and executable; each thread sees it RW or RX (jit_thread_rw).
bool map_jit_region(size_t size, void** rx, void** rw) {
#if TARGET_OS_IPHONE
    if (!jit_traced() && !purplish_jit_granted()) return false;
#endif
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) { fprintf(stderr, "[jit] MAP_JIT pool of %zu MB: %s\n", size >> 20, strerror(errno)); return false; }
    *rx = *rw = p;
    return true;
}

void gov_start();   // JIT memory governor (below), started once the pool is up

// Shared pool: prepared once (iOS: before the debugger detaches), handed out in slices.
// IOSUSER_JIT_POOL_MB: pool size (iOS default 192; macOS default off = one region per chunk).
// Any size works: every JIT chunk has helpers within B/BL range and far block links fall back to
// the dispatcher, so a space's chunks need not be within B/BL range. Placement still keeps most
// links direct: a new chunk goes to the free slice nearest the space's current chunk, and big
// chunks (>= 2 MB: the shared-cache space's 4 MB chunks) come from the top of the pool, small ones
// (per-task 64 KB chunks) from the bottom, so the shared-cache space stays contiguous.
struct Pool {
    std::mutex mu;
    bool init = false, on = false, stats = false;
    char *rx = nullptr, *rw = nullptr;
    size_t size = 0, bump = 0, top = 0, nalloc = 0, nfree = 0, live = 0, peak = 0, next_report = 0;
    struct Slice { size_t off, len; };
    std::vector<Slice> freed;   // sorted by offset, coalesced, never touching `bump` or `top`
    // Freed code pages go back to the OS (IOSUSER_JIT_POOL_RELEASE=0: keep them). MADV_FREE_REUSABLE on
    // the RW alias, like libmalloc: Darwin drops the pages from phys_footprint at once (plain MADV_FREE
    // and MADV_DONTNEED leave it unchanged on this shared, twice-mapped object; REUSABLE on the RX view
    // fails). The RX mapping stays as it is. alloc() takes pages back with MADV_FREE_REUSE first.
    // A page goes back only after it has been free for kGiveAfter seconds (IOSUSER_JIT_POOL_RELEASE_SECS),
    // so code freed and soon reused (task exit + respawn, reclaim + refill) never takes that path; under
    // host memory pressure (purplish_jit_pool_trim) for kPressureWindow seconds, at once.
    static constexpr size_t kPg = 0x4000;   // slices are 16 KB aligned (oaknut_dual_map_alloc)
    static constexpr uint32_t kPressureWindow = 15;
    bool give_back = true;
    uint32_t give_after = 30;
    std::vector<uint8_t> given;              // per 16 KB page: 1 = given back, not taken again yet
    std::vector<uint32_t> freed_at;          // per page: whole seconds since t0 + 1 when freed, 0 = in use
    size_t given_bytes = 0, refaulted = 0, next_refault_log = 1;
    uint32_t last_sweep = 0, pressure_until = 0;
    std::chrono::steady_clock::time_point t0;

    void setup() {
        if (init) return;
        init = true;
#if TARGET_OS_IPHONE
        size_t mb = 192;
#else
        size_t mb = 0;
#endif
        if (const char* e = getenv("IOSUSER_JIT_POOL_MB")) mb = (size_t)atol(e);
        stats = getenv("IOSUSER_JIT_STATS") != nullptr;
        if (const char* e = getenv("IOSUSER_JIT_POOL_RELEASE")) give_back = atoi(e) != 0;
        if (const char* e = getenv("IOSUSER_JIT_POOL_RELEASE_SECS")) give_after = (uint32_t)atol(e);
        t0 = std::chrono::steady_clock::now();
        if (!mb) return;
        size = mb << 20;
        top = size;
        void *x, *w;
        // Single-mapping modes (flip, MAP_JIT): no alias. Only the first MAP_JIT mmap of the process may work: if it
        // fails, the dual map is all that is left.
        if (g_wx == kWxDual) {
            const int want = pick_mode();
            if (want != kWxDual) {
                jit_step("jit: %s; mapping a %zu MB %s pool", g_mode_why, size >> 20, mode_name(want));
                const bool ok = want == kWxFlip ? map_flip_region(size, &x, &w) : map_jit_region(size, &x, &w);
                if (!ok) {
                    const size_t n = strlen(g_mode_why);
                    snprintf(g_mode_why + n, sizeof g_mode_why - n, "; %s mmap failed (%s)", mode_name(want), strerror(errno));
                    fprintf(stderr, "[jit] %s pool failed: dual map\n", mode_name(want));
                } else {
                    if (want == kWxFlip) {
                        g_flip_base = (char*)x;
                        g_flip_size = size;
                        g_flip_writers = new std::atomic<uint16_t>[size / kFlipPg]();
                        flip_install();
                    }
                    g_wx = want;
                    give_back = false;   // REUSABLE / refault on these pages under SPTM: untested, keep the pages
                }
            }
        }
        // The reservation must fit the address space (RX + RW alias): retry at 3/4 and 1/2.
        bool mapped = g_wx != kWxDual || map_region(size, &x, &w);
        for (int i = 0; !mapped && i < 2; i++) {
            fprintf(stderr, "[jit] pool of %zu MB failed, trying %zu MB\n", size >> 20, (size * 3 / 4) >> 20);
            size = (size * 3 / 4) & ~(size_t)0x3fff;
            mapped = map_region(size, &x, &w);
        }
        if (!mapped) { fprintf(stderr, "[jit] pool of %zu MB failed\n", mb); return; }
        mb = size >> 20;
        top = size;
        rx = (char*)x; rw = (char*)w; on = true;
        if (give_back) { given.assign(size / kPg, 0); freed_at.assign(size / kPg, 0); }
        next_report = 8u << 20;
        fprintf(stderr, "[jit] pool %zu MB ready at RX %p RW %p, %s\n", mb, (void*)rx, (void*)rw, purplish_jit_mode());
        jit_step("jit: pool %zu MB ready at RX %p RW %p, %s (%s)", mb, (void*)rx, (void*)rw, purplish_jit_mode(), g_mode_why);
        gov_start();
        if (stats) {
            // IOSUSER_JIT_STATS_SECS: report interval (default 10 s).
            double every = 10;
            if (const char* e = getenv("IOSUSER_JIT_STATS_SECS")) every = atof(e) > 0 ? atof(e) : 10;
            std::thread([this, every] {
                for (;;) {
                    std::this_thread::sleep_for(std::chrono::duration<double>(every));
                    size_t sc = 0, task = 0, nt = 0, tails = 0;
                    dynarmic_jit_space_stats(&sc, &task, &nt, &tails);
                    unsigned long long rc = 0, rb = 0, af = 0, sm = 0, bl = 0;
                    dynarmic_jit_pressure_stats(&rc, &rb, &af, &sm, &bl);
                    std::lock_guard<std::mutex> g(mu);
                    sweep(false);
                    size_t largest = 0;
                    for (auto& f : freed) largest = f.len > largest ? f.len : largest;
                    if (top > bump && top - bump > largest) largest = top - bump;
                    fprintf(stderr, "[jit] pool @%.0f s: live %.1f MB, high-water %.1f MB of %zu MB, %zu free slices (largest free %.1f MB), far links %llu, "
                                    "chunk tails %.1f MB live (%.1f MB total); SC space %.1f MB, %zu task spaces %.1f MB; "
                                    "reclaims %llu (%.1f MB), alloc failures %llu, smaller chunks %llu, CodeMemoryLow exits %llu; given back %.1f MB, refaulted %zu pages; governor level %d, refusals %llu\n",
                            secs(), live / 1048576.0, hw() / 1048576.0, size >> 20, freed.size(), largest / 1048576.0, dynarmic_jit_far_links(),
                            tails / 1048576.0, dynarmic_jit_tail_waste() / 1048576.0, sc / 1048576.0, nt, task / 1048576.0,
                            rc, rb / 1048576.0, af, sm, bl, given_bytes / 1048576.0, refaulted, gov_level.load(), gov_refusals);
                    size_t s64 = 0, t64 = 0, nt64 = 0, th64 = 0, nth64 = 0;
                    dynarmic_jit_space_stats64(&s64, &t64, &nt64, &th64, &nth64);
                    if (s64 | t64 | th64)
                        fprintf(stderr, "[jit] a64 spaces: shared %.1f MB, %zu tasks %.1f MB, %zu threads %.1f MB\n",
                                s64 / 1048576.0, nt64, t64 / 1048576.0, nth64, th64 / 1048576.0);
                }
            }).detach();
        }
    }

    uint32_t now_s() const { return (uint32_t)secs() + 1; }
    // Give back every free page that has waited long enough (all free pages when forced), one madvise per run.
    void sweep(bool force) {
        if (given.empty()) return;
        const uint32_t now = now_s();
        if (!force && now < pressure_until) force = true;
        if (!force && now - last_sweep < 5) return;
        last_sweep = now;
        const size_t n = given.size();
        auto ready = [&](size_t p) { return freed_at[p] && !given[p] && (force || now - freed_at[p] >= give_after); };
        for (size_t p = 0; p < n;) {
            if (!ready(p)) { p++; continue; }
            size_t q = p;
            while (q < n && ready(q)) q++;
            if (madvise(rw + p * kPg, (q - p) * kPg, MADV_FREE_REUSABLE) == 0) {
                for (size_t i = p; i < q; i++) given[i] = 1;
                given_bytes += (q - p) * kPg;
            }
            p = q;
        }
    }
    // Every page not handed out (bump area and free slices): given back at once, counted as free since now.
    void give_unused() {
        if (given.empty()) return;
        const uint32_t now = now_s();
        auto mark = [&](size_t o, size_t l) { for (size_t p = o / kPg, e = (o + l) / kPg; p < e; p++) if (!freed_at[p]) freed_at[p] = now; };
        if (top > bump) mark(bump, top - bump);
        for (auto& f : freed) mark(f.off, f.len);
        sweep(true);
    }
    void pressure() {
        pressure_until = now_s() + kPressureWindow;
        sweep(true);
    }
    // [off, off+len) freed / handed out again (taken back with MADV_FREE_REUSE where given).
    void give(size_t off, size_t len) {
        if (given.empty()) return;
        const uint32_t now = now_s();
        for (size_t p = off / kPg, e = (off + len) / kPg; p < e; p++) freed_at[p] = now;
        sweep(false);
    }
    void take(size_t off, size_t len) {
        if (given.empty()) return;
        size_t p = off / kPg;
        const size_t e = (off + len) / kPg;
        while (p < e) {
            freed_at[p] = 0;
            if (!given[p]) { p++; continue; }
            size_t q = p;
            while (q < e && given[q]) {
                // Not resident: iOS took the page, the next write gets a new physical page (the TXM question).
                char v = 0;
                if (mincore(rw + q * kPg, 1, &v) == 0 && !(v & MINCORE_INCORE)) refaulted++;
                freed_at[q] = 0; given[q++] = 0; given_bytes -= kPg;
            }
            madvise(rw + p * kPg, (q - p) * kPg, MADV_FREE_REUSE);
            if (refaulted >= next_refault_log) {
                fprintf(stderr, "[jit] pool: %zu given-back pages were taken by iOS and are now reused for code\n", refaulted);
                next_refault_log = refaulted * 2;
            }
            p = q;
        }
        sweep(false);
    }

    size_t hw() const { return bump + (size - top); }   // bytes ever handed out from the two bump ends

    double secs() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    }

    void report_growth() {
        if (live > peak) peak = live;
        if (!stats || live < next_report) return;
        while (next_report <= live) next_report += 8u << 20;
        fprintf(stderr, "[jit] pool live %zu MB of %zu MB at %.1f s (high-water %zu MB, %zu free slices)\n",
                live >> 20, size >> 20, secs(), hw() >> 20, freed.size());
    }

    // JIT memory governor level (gov_loop): 0 green, 1 yellow, 2 red, 3 critical. In red and above, new code
    // memory comes only from pages that are still resident (freed, not given back), so it costs no footprint;
    // below kBootFloor of live code the pool is never refused (iOS itself needs ~140 MB at Home).
    std::atomic<int> gov_level{0};
    // Set when red would end the run (no app left to close, purplish_jit_pool_relax): new code may take given-back
    // pages again until the governor leaves red. A little more footprint beats stopping iOS.
    std::atomic<bool> tight_off{false};
    static constexpr size_t kBootFloor = 160u << 20;
    unsigned long long gov_refusals = 0;
    bool resident_range(size_t off, size_t len) const {
        if (given.empty()) return true;
        for (size_t p = off / kPg, e = (off + len) / kPg; p < e; p++) if (given[p]) return false;
        return true;
    }

    // Placement. Candidates: a place in each free slice (the end nearest `hint`) and the bump ends. Among those
    // within branch reach of the hint (kReach: links stay direct), the smallest slice that fits (best fit keeps
    // big holes whole), then the nearest; with none in reach, the nearest. Without a hint (a new space's first
    // chunk): best fit anywhere. Bump ends: big chunks (>= 2 MB) take the top, small ones the bottom, and a chunk
    // whose hint lies in the top region (a shared-cache space whose chunk was halved below 2 MB) may take the
    // top too, so shared-cache code stays together and away from per-task code.
    static constexpr size_t kReach = 120u << 20;
    bool alloc(size_t len, size_t hint, size_t* out) {
        size_t best_i = SIZE_MAX, best_off = 0, best_d = SIZE_MAX, best_len = SIZE_MAX;
        bool best_in = false;
        const bool tight = gov_level.load(std::memory_order_relaxed) >= 2 && live >= kBootFloor &&
                           !tight_off.load(std::memory_order_relaxed);
        auto consider = [&](size_t i, size_t off, size_t slice_len) {
            if (tight && !resident_range(off, len)) return;   // would need new resident pages
            const size_t d = hint == SIZE_MAX ? 0 : (off > hint ? off - hint : hint - off);
            const bool in = d <= kReach;
            bool better;
            if (in != best_in) better = in;
            else if (in) better = slice_len < best_len || (slice_len == best_len && d < best_d);
            else better = d < best_d;
            if (best_i == SIZE_MAX || better) { best_i = i; best_off = off; best_d = d; best_len = slice_len; best_in = in; }
        };
        for (size_t i = 0; i < freed.size(); i++) {
            const Slice& f = freed[i];
            if (f.len < len) continue;
            // Within the slice, take the end that is closest to the hint.
            if (hint != SIZE_MAX && hint > f.off) {
                size_t off = hint >= f.off + f.len - len ? f.off + f.len - len : hint;
                consider(i, off, f.len);
            } else {
                consider(i, f.off, f.len);
            }
        }
        const bool big = len >= (2u << 20);
        const bool top_class = big || (hint != SIZE_MAX && hint >= top);
        if (bump + len <= top) {
            const size_t open = top - bump;   // the bump area counts as one big slice: holes go first
            if (top_class) consider(SIZE_MAX - 2, top - len, open);
            if (!big) consider(SIZE_MAX - 1, bump, open);
        }
        if (best_i == SIZE_MAX) {
            if (tight) gov_refusals++;
            return false;
        }
        if (best_i == SIZE_MAX - 2) {
            top -= len;
            nalloc++;
        } else if (best_i == SIZE_MAX - 1) {
            bump += len;
            nalloc++;
        } else {
            Slice f = freed[best_i];
            freed.erase(freed.begin() + best_i);
            const size_t head = best_off - f.off, tail = f.off + f.len - (best_off + len);
            size_t at = best_i;
            if (head) freed.insert(freed.begin() + at++, Slice{f.off, head});
            if (tail) freed.insert(freed.begin() + at, Slice{best_off + len, tail});
        }
        *out = best_off;
        take(best_off, len);
        live += len;
        report_growth();
        return true;
    }

    void release(size_t off, size_t len) {
        nfree++;
        live -= len;
        give(off, len);
        auto it = std::lower_bound(freed.begin(), freed.end(), off, [](const Slice& s, size_t o) { return s.off < o; });
        it = freed.insert(it, Slice{off, len});
        // Merge with the next, then the previous neighbour.
        if (it + 1 != freed.end() && it->off + it->len == (it + 1)->off) {
            it->len += (it + 1)->len;
            freed.erase(it + 1);
        }
        if (it != freed.begin() && (it - 1)->off + (it - 1)->len == it->off) {
            (it - 1)->len += it->len;
            it = freed.erase(it) - 1;
        }
        // A free slice touching either bump end goes back to the bump area.
        if (it->off + it->len == bump) {
            bump = it->off;
            freed.erase(it);
        } else if (it->off == top) {
            top += it->len;
            freed.erase(it);
        }
    }
};
Pool g_pool;

// ---- JIT memory governor ----
// One thread polls the memory iOS still lets this app use (os_proc_available_memory: covers JIT code, guest
// memory, GL and everything else) every 250 ms and acts in stages before jetsam would:
//   yellow (< 1000 MB): free JIT pages go back at once (Pool::pressure); below 800 MB also the host pressure path
//                      (relieve_memory_pressure: suspended guest apps are killed, the rest get the pressure note);
//   red    (< 600 MB, left only above 800 MB): new code memory only from still-resident pages (Pool::alloc), the
//                      normal reclaim / wait / kill path in dynarmic handles the rest;
//   critical (< 300 MB; all four thresholds scale down with app budgets under ~6 GB, see gov_loop): kill a guest app now (suspended first, else the biggest installed one, frontmost too):
//                      one guest app is cheaper than jetsam of the whole emulator.
// 0 from os_proc_available_memory means unknown: no limit. macOS (no jetsam): IOSUSER_JIT_BUDGET_MB=<n> fakes a
// limit of n MB of phys_footprint, for tests. IOSUSER_JIT_GOVERNOR=0: off.
int (*g_gov_pressure)(const char*) = nullptr;   // host pressure path (native/main.cpp)
bool (*g_gov_kill)(bool) = nullptr;             // Kernel::kill_for_code_pool(suspended_only)

double gov_footprint_mb() {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) != KERN_SUCCESS) return 0;
    return i.phys_footprint / 1048576.0;
}

long gov_avail_mb() {
    static const char* fake = getenv("IOSUSER_JIT_BUDGET_MB");
    if (fake) return atol(fake) - (long)gov_footprint_mb();
#if TARGET_OS_IPHONE
    return (long)(os_proc_available_memory() >> 20);
#else
    return 0;
#endif
}

void gov_loop() {
    using clk = std::chrono::steady_clock;
    const char* names[] = {"green", "yellow", "red", "critical"};
    long prev = 0, max_drop = 0;
    int level = 0;
    clk::time_point last_trim{}, last_pressure{}, next_kill{};
    bool said_nothing = false;
    // Thresholds for an app budget of ~6 GB (8 GB phones). Smaller budgets (iPhone 8 Plus: ~2.1 GB) scale them
    // down by the same share, so a game using ~1.5 GB there is not held in red with a quarter of the budget free.
    long t_yellow = 1000, t_press = 800, t_red = 600, t_crit = 300;
    bool scaled = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const long a = gov_avail_mb();
        if (a <= 0) { if (level) { level = 0; g_pool.gov_level.store(0); } prev = 0; continue; }
        // Largest drop in one tick: the margins below must stay well above it (game loads, GL allocations).
        if (prev && prev - a > max_drop) {
            max_drop = prev - a;
            if (max_drop >= 32) fprintf(stderr, "[jitgov] largest drop so far: %ld MB in 250 ms (available %ld MB)\n", max_drop, a);
        }
        prev = a;
        if (!scaled) {
            scaled = true;
            const double budget = a + gov_footprint_mb();
            if (budget > 0 && budget < 6000) {
                const double f = budget / 6000;
                t_yellow = (long)(1000 * f); t_press = (long)(800 * f); t_red = (long)(600 * f); t_crit = (long)(300 * f);
                fprintf(stderr, "[jitgov] app budget %.0f MB: yellow < %ld, red < %ld (leave above %ld), critical < %ld MB\n",
                        budget, t_yellow, t_red, t_press, t_crit);
            }
        }
        // Margins: the largest 250 ms drop seen on an iPhone 16 Pro (iOS 6 boot, Epic Citadel) was ~300 MB, so red
        // starts at twice that.
        int l = a < t_crit ? 3 : a < t_red ? 2 : a < t_yellow ? 1 : 0;
        if (level >= 2 && l < 2 && a < t_press) l = 2;   // hysteresis: leave red only above t_press
        if (l != level) {
            size_t live, given;
            { std::lock_guard<std::mutex> g(g_pool.mu); live = g_pool.live; given = g_pool.given_bytes; }
            fprintf(stderr, "[jitgov] %s -> %s: available %ld MB, footprint %.0f MB, JIT live %.1f MB, given back %.1f MB\n",
                    names[level], names[l], a, gov_footprint_mb(), live / 1048576.0, given / 1048576.0);
            level = l;
            g_pool.gov_level.store(l, std::memory_order_relaxed);
            if (l < 2) g_pool.tight_off.store(false, std::memory_order_relaxed);
        }
        const auto now = clk::now();
        if (l >= 1 && now - last_trim > std::chrono::seconds(10)) {
            last_trim = now;
            std::lock_guard<std::mutex> g(g_pool.mu);
            g_pool.pressure();
        }
        if (a < t_press && g_gov_pressure && now - last_pressure > std::chrono::seconds(10)) {
            last_pressure = now;
            g_gov_pressure("JIT memory governor");
        }
        if (l == 3 && g_gov_kill && now >= next_kill) {
            const bool killed = g_gov_kill(true) || g_gov_kill(false);
            // Nothing to kill: try again in 10 s (and say so once per critical spell).
            next_kill = now + std::chrono::seconds(killed ? 1 : 10);
            if (killed || !said_nothing) fprintf(stderr, "[jitgov] critical (available %ld MB): %s\n", a, killed ? "killed a guest app" : "no guest app left to kill");
            said_nothing = !killed;
        }
        if (l < 3) said_nothing = false;
    }
}

void gov_start() {
    static bool started = false;
    if (started) return;
    started = true;
    if (const char* e = getenv("IOSUSER_JIT_GOVERNOR"); e && atoi(e) == 0) return;
    std::thread([] { pthread_setname_np("jit governor"); gov_loop(); }).detach();
}

#if TARGET_OS_IPHONE
// Prepare the pool during image init, while the launch debugger is attached (apprt detaches it before
// the emulator starts). This used to be a side effect of dynarmic's spin lock static initializer, which
// now builds its code lazily. Without a debugger the pool stays off (purplish_jit_pool_usage is false).
struct PoolEarlySetup {
    PoolEarlySetup() { std::lock_guard<std::mutex> g(g_pool.mu); g_pool.setup(); }
} g_pool_early;
#endif

}  // namespace

extern "C" bool oaknut_dual_map_alloc(size_t size, const void* near_hint, void** rx, void** rw) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    g_pool.setup();
    if (!g_pool.on) return map_region(size, rx, rw);
    size = (size + 0x3fff) & ~(size_t)0x3fff;
    size_t hint = SIZE_MAX;
    if (near_hint && (const char*)near_hint >= g_pool.rx && (const char*)near_hint <= g_pool.rx + g_pool.size)
        hint = (size_t)((const char*)near_hint - g_pool.rx);
    size_t off;
    if (!g_pool.alloc(size, hint, &off)) {
        // The caller (dynarmic AddChunk) reclaims idle task spaces and retries smaller: log the 1st, 2nd,
        // 4th, ... failure only.
        static unsigned long long fails = 0;
        const unsigned long long k = ++fails;
        if ((k & (k - 1)) != 0) return false;
        size_t largest = 0;
        for (auto& f : g_pool.freed) largest = f.len > largest ? f.len : largest;
        fprintf(stderr, "[jit] pool exhausted (%zu of %zu MB live, asked %zu KB; high-water %zu MB, fresh %zu freed-total %zu, "
                "%zu free slices, largest %zu KB)\n",
                g_pool.live >> 20, g_pool.size >> 20, size >> 10, g_pool.hw() >> 20, g_pool.nalloc, g_pool.nfree,
                g_pool.freed.size(), largest >> 10);
        return false;
    }
    *rx = g_pool.rx + off; *rw = g_pool.rw + off;
    return true;
}

extern "C" void oaknut_dual_map_free(void* rx, void* rw, size_t size) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) {
        if (rw) munmap(rw, size);
        if (rx) munmap(rx, size);
        return;
    }
    size = (size + 0x3fff) & ~(size_t)0x3fff;
    g_pool.release((size_t)((char*)rx - g_pool.rx), size);
}

// Late attach (StikDebug attaches after the app has launched): set the pool up now if the image-init
// attempt found no debugger. Call only while a debugger that handles brk #0xf00d is attached.
extern "C" bool purplish_jit_pool_setup_late(void) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) { g_pool.init = false; g_pool.setup(); }
    return g_pool.on;
}

// Pool use for diagnostics (IOSUSER_JIT_STATS); returns false when no pool is in use.
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) return false;
    *live = g_pool.live; *high_water = g_pool.hw(); *size = g_pool.size;
    return true;
}

// Last step before the run ends out of JIT cache (no app left to close): if the governor's red limit is what
// refuses code memory (only resident pages), lift it until the governor leaves red. Returns true when lifted
// now (the caller waits again), false when it was not in effect or already lifted (the pool is really full).
extern "C" bool purplish_jit_pool_relax(void) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on || g_pool.gov_level.load() < 2 || g_pool.live < g_pool.kBootFloor || g_pool.tight_off.load()) return false;
    g_pool.tight_off.store(true);
    size_t given = g_pool.given_bytes;
    fprintf(stderr, "[jit] JIT cache full in red and no app to close: new code may use given-back pages again "
                    "(%.1f MB) rather than stop iOS\n", given / 1048576.0);
    return true;
}

// Host memory pressure (app backgrounded / memory warning): give free JIT pages back now, and pages freed in
// the next few seconds (the guest apps the pressure kills) as soon as they are freed.
extern "C" void purplish_jit_pool_trim(void) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (g_pool.on) g_pool.pressure();
}

// ---- JIT pool probe (device test for give-back under iOS 26 TXM) ----
// Runs once at launch after the debugger detached, before the guest boots (apprt/ios/main.mm). Answers:
//  - does MADV_FREE_REUSABLE on the RW alias lower phys_footprint on this device?
//  - does code written into a page iOS replaced (new physical page after MADV_PAGEOUT / MADV_ZERO / reclaim) still
//    run through the RX view?
//  - address-space headroom (largest free hole, PROT_NONE reservations that still fit).
// Then (IOSUSER_JIT_POOL_GIVE_INITIAL, default 1) gives every never-used pool page back: prepare dirtied them all.
// Crash safety: <docs>/jitprobe.marker is written before each risky step and removed after; a marker left by a
// crash turns the probe and all give-back off for the next launches (delete the file to try again).
#include <csetjmp>
#include <csignal>
#include <string>
#include <libkern/OSCacheControl.h>
namespace {
double probe_fp() {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n) != KERN_SUCCESS) return -1;
    return i.phys_footprint / 1048576.0;
}
sigjmp_buf g_probe_jb;
volatile sig_atomic_t g_probe_sig = 0;
void probe_handler(int s, siginfo_t* si, void* ctx) {
    if ((s == SIGBUS || s == SIGSEGV) && flip_handle(si, ctx)) return;   // flip mode: a write fault is normal
    g_probe_sig = s;
    siglongjmp(g_probe_jb, 1);
}
bool resident(const void* p) {
    char v = 0;
    return mincore(p, 1, &v) == 0 && (v & MINCORE_INCORE);
}
// Write `mov w0, #k; ret` at page p through RW, call it through RX. Returns k, or -signal.
// Single-mapping modes: the write runs under the handler too (flip: write faults go to flip_handle).
int probe_call(char* rw, char* rx, int k) {
    uint32_t code[2] = {0x52800000u | ((uint32_t)k << 5), 0xd65f03c0u};
    struct sigaction sa = {}, o1, o2, o3, o4;
    sa.sa_sigaction = probe_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGBUS, &sa, &o1); sigaction(SIGSEGV, &sa, &o2); sigaction(SIGILL, &sa, &o3); sigaction(SIGTRAP, &sa, &o4);
    int r;
    g_probe_sig = 0;
    const int depth = oaknut_jit_write_depth();
    if (sigsetjmp(g_probe_jb, 1) == 0) {
        jit_step("jit check: switch to write, write stub at %p", (void*)rw);
        oaknut_jit_write_begin();
        memcpy(rw, code, sizeof code);
        jit_step("jit check: stub written, switch to run");
        oaknut_jit_write_end();
        sys_icache_invalidate(rx, sizeof code);
        jit_step("jit check: calling stub at %p", (void*)rx);
        r = reinterpret_cast<int (*)()>(rx)();
    } else {
        r = -(int)g_probe_sig;
        oaknut_jit_write_restore(depth);
    }
    jit_step("jit check: stub returned %d (%d expected; negative = signal)", r, k);
    sigaction(SIGBUS, &o1, nullptr); sigaction(SIGSEGV, &o2, nullptr); sigaction(SIGILL, &o3, nullptr); sigaction(SIGTRAP, &o4, nullptr);
    return r;
}
void probe_va() {
    task_vm_info_data_t i; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&i, &n);
    vm_address_t a = (vm_address_t)i.min_address, prev_end = (vm_address_t)i.min_address;
    uint64_t free_total = 0, largest = 0;
    for (;;) {
        vm_size_t sz = 0; natural_t depth = 0;
        vm_region_submap_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (vm_region_recurse_64(mach_task_self(), &a, &sz, &depth, (vm_region_recurse_info_64_t)&info, &cnt) != KERN_SUCCESS) break;
        if (a > prev_end) { uint64_t h = a - prev_end; free_total += h; if (h > largest) largest = h; }
        prev_end = a + sz;
        a += sz;
    }
    if (i.max_address > prev_end) { uint64_t h = i.max_address - prev_end; free_total += h; if (h > largest) largest = h; }
    char fits[320] = {}; size_t fl = 0;
    for (size_t mb : {4096, 3072, 2048, 1536, 1024, 768}) {
        void* p = mmap(nullptr, mb << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        const bool ok = p != MAP_FAILED;
        if (ok) munmap(p, mb << 20);
        fl += snprintf(fits + fl, sizeof fits - fl, " %zu:%s", mb, ok ? "ok" : "no");
    }
    for (size_t mb : {4096, 2048, 1536}) {   // does a heap VM tag get a different (bigger) range? (iOS 16 test)
        void* p = mmap(nullptr, mb << 20, PROT_NONE, MAP_PRIVATE | MAP_ANON, VM_MAKE_TAG(VM_MEMORY_MALLOC_LARGE), 0);
        const bool ok = p != MAP_FAILED;
        if (ok) munmap(p, mb << 20);
        fl += snprintf(fits + fl, sizeof fits - fl, " tagged%zu:%s%s", mb, ok ? "ok" : "no", ok ? "" : "");
        if (ok) { fl += snprintf(fits + fl, sizeof fits - fl, "@%p", p); }
    }
    fprintf(stderr, "[jitprobe] VA: range %.1f GB, used (virtual_size) %.1f GB, free %.1f GB, largest hole %.1f GB; PROT_NONE MB fits%s\n",
            (i.max_address - i.min_address) / 1073741824.0, i.virtual_size / 1073741824.0, free_total / 1073741824.0,
            largest / 1073741824.0, fits);
}
}  // namespace

// Does the pool run code? Calls a two-instruction stub in its first and last page. A prepare the debugger did not
// complete leaves the RX view unexecutable: the first JIT block then dies with KERN_CODESIGN_ERROR (16 Pro crash
// 2026-12-11: footprint stayed 16 MB after prepare, probe control call SIGBUS, guest launchd died at pool+0xb60).
// reprepare (iOS 26+, a debugger that speaks brk #0xf00d still attached): ask it to prepare the pool again, twice.
// Call before the emulator allocates code memory: the stubs are written at the pool's two ends.
extern "C" bool purplish_jit_pool_verify(bool reprepare) {
    std::lock_guard<std::mutex> g(g_pool.mu);
    if (!g_pool.on) return false;
    auto runs = [] {
        const size_t last = g_pool.size - Pool::kPg;
        const int a = probe_call(g_pool.rw, g_pool.rx, 7);
        const int b = probe_call(g_pool.rw + last, g_pool.rx + last, 9);
        if (a == 7 && b == 9) {
            oaknut_jit_write_begin();
            memset(g_pool.rw, 0, 8);
            memset(g_pool.rw + last, 0, 8);
            oaknut_jit_write_end();
        }
        if (a != 7 || b != 9) fprintf(stderr, "[jit] pool check: first page %d, last page %d (negative = signal)\n", a, b);
        return a == 7 && b == 9;
    };
    while (g_wx != kWxDual) {
        // A launch killed here (not a signal) leaves jitmode.trying: the next launch skips this mode (pick_mode).
        const char* m = mode_name(g_wx);
        if (FILE* f = fopen(jitmode_file("jitmode.trying").c_str(), "w")) { fputs(m, f); fclose(f); }
        const bool ok = runs() && !getenv("IOSUSER_JIT_MODE_FAIL");   // _FAIL: test the fallback
        remove(jitmode_file("jitmode.trying").c_str());
        if (ok) return true;
        // Nothing is in the pool yet (verify runs before the emulator allocates code memory): map it again in the
        // next mode pick_mode allows (a forced mode falls back to the dual map).
        fprintf(stderr, "[jit] %s pool does not run code: trying the next mode\n", m);
        jit_step("jit: %s pool does not run code: next mode", m);
        mode_died(m);
        munmap(g_pool.rx, g_pool.size);
        g_wx = kWxDual;
        g_pool.init = false; g_pool.on = false; g_pool.rx = g_pool.rw = nullptr;
        g_pool.given.clear(); g_pool.freed_at.clear(); g_pool.freed.clear();
        g_pool.bump = g_pool.live = g_pool.nalloc = g_pool.nfree = 0;
        if (getenv("PURPLISH_JIT_MODE")) setenv("PURPLISH_JIT_MODE", "dual", 1);
        g_pool.setup();
        if (!g_pool.on) return false;
    }
    // reprepare = iOS 26+ with the debugger still attached. A page the debugger blessed was written by it, so it is
    // resident; an unblessed one never was. Calling into an unblessed page under the debugger does not signal us: the
    // fault stops at the debugger and the check hangs (iOS 27 2026-12-13: StikJIT blessed a pool at 0x7000000000 at
    // the wrong address). So look first; this runs no code. mincore failing = unknown: call as before.
    auto blessed = [&] {
        if (!reprepare) return true;
        char a = 0, b = 0;
        const size_t last = g_pool.size - Pool::kPg;
        if (mincore(g_pool.rx, 1, &a) != 0 || mincore(g_pool.rx + last, 1, &b) != 0) return true;
        const bool ok = (a & MINCORE_INCORE) && (b & MINCORE_INCORE);
        jit_step("jit check: pool pages %s by the debugger (first %d, last %d)", ok ? "blessed" : "NOT blessed", a & 1, b & 1);
        return ok;
    };
    if (blessed() && runs()) return true;
#if TARGET_OS_IPHONE
    for (int i = 1; reprepare && i <= 2 && jit_traced(); i++) {
        fprintf(stderr, "[jit] pool does not run code: asking the debugger to prepare it again (try %d)\n", i);
        purplish_jit_prepare(g_pool.rx, g_pool.size);
        if (blessed() && runs()) { fprintf(stderr, "[jit] pool runs code after prepare try %d\n", i); return true; }
    }
#endif
    fprintf(stderr, "[jit] pool cannot run code: no JIT\n");
    return false;
}

extern "C" void purplish_jit_pool_probe(const char* docs) {
    if (const char* e = getenv("IOSUSER_JIT_POOL_PROBE"); e && atoi(e) == 0) return;   // A/B: no probe
    if (g_wx != kWxDual) {   // the probe writes the pool without the write scopes; it is a dual-map test
        fprintf(stderr, "[jitprobe] off: %s pool\n", mode_name(g_wx));
        return;
    }
    const std::string marker = std::string(docs ? docs : ".") + "/jitprobe.marker";
    auto mark = [&](const char* step) { if (FILE* f = fopen(marker.c_str(), "w")) { fputs(step, f); fclose(f); } };
    if (FILE* f = fopen(marker.c_str(), "r")) {
        char step[64] = {}; fgets(step, sizeof step, f); fclose(f);
        fprintf(stderr, "[jitprobe] a previous launch died in step '%s': probe and pool give-back OFF (delete %s to retry)\n", step, marker.c_str());
        std::lock_guard<std::mutex> g(g_pool.mu);
        g_pool.give_back = false; g_pool.given.clear(); g_pool.freed_at.clear();
        return;
    }
    probe_va();
    size_t off = 0;
    const size_t len = 64u << 20;
    {
        std::lock_guard<std::mutex> g(g_pool.mu);
        g_pool.setup();
        if (!g_pool.on || !g_pool.alloc(len, SIZE_MAX, &off)) { fprintf(stderr, "[jitprobe] no pool slice\n"); return; }
    }
    char* const rw = g_pool.rw + off;
    char* const rx = g_pool.rx + off;
    const size_t P = Pool::kPg;
    mark("control");
    const int c0 = probe_call(rw, rx, 1);   // a page prepared by the debugger
    const double fu = probe_fp();
    for (size_t i = P; i < len; i += P) rw[i] = 1;   // make the slice resident (already is on iOS 26: prepare wrote it)
    const double f0 = probe_fp();
    fprintf(stderr, "[jitprobe] touching the 64 MB slice raised footprint %.1f -> %.1f MB (~0 = prepare already dirtied it)\n", fu, f0);
    int rr = madvise(rw, len, MADV_FREE_REUSABLE);
    const double f1 = probe_fp();
    const bool res_after = resident(rw + 8 * P);
    madvise(rw, len, MADV_FREE_REUSE);
    const double f2 = probe_fp();
    fprintf(stderr, "[jitprobe] control call %d; REUSABLE 64 MB ret %d: footprint %.1f -> %.1f MB (-%.1f), REUSE -> %.1f MB; page still resident %d\n",
            c0, rr, f0, f1, f0 - f1, f2, (int)res_after);
    // Fresh physical pages: MADV_PAGEOUT (compress now, refault = new frame) and MADV_ZERO.
    char* const pg_out = rw + 16 * P;
    char* const pg_out_x = rx + 16 * P;
    const int po = madvise(pg_out, P, MADV_PAGEOUT);
    const bool po_res = resident(pg_out);
    mark("pageout");
    const int c1 = probe_call(pg_out, pg_out_x, 2);
    char* const pg_z = rw + 32 * P;
    const int z = madvise(pg_z, P, MADV_ZERO);
    mark("zero");
    const int c2 = probe_call(pg_z, rx + 32 * P, 3);
    // REUSABLE, then memory pressure has not taken the page: emulate the reclaim path the best we can by
    // REUSABLE + PAGEOUT on one page (non-resident REUSABLE page refaults as a fresh zero page).
    char* const pg_r = rw + 48 * P;
    madvise(pg_r, P, MADV_FREE_REUSABLE);
    const int po2 = madvise(pg_r, P, MADV_PAGEOUT);
    const bool r_res = resident(pg_r);
    madvise(pg_r, P, MADV_FREE_REUSE);
    mark("reusable-pageout");
    const int c3 = probe_call(pg_r, rx + 48 * P, 4);
    remove(marker.c_str());
    fprintf(stderr, "[jitprobe] fresh pages: PAGEOUT ret %d (resident after %d) call %d; ZERO ret %d call %d; REUSABLE+PAGEOUT ret %d (resident after %d) call %d\n",
            po, (int)po_res, c1, z, c2, po2, (int)r_res, c3);
    const bool all_ok = c0 == 1 && c1 == 2 && c2 == 3 && c3 == 4;
    fprintf(stderr, "[jitprobe] RESULT: %s\n", all_ok ? "code runs from re-faulted pages" : "FAILED: some call did not return");
    std::lock_guard<std::mutex> g(g_pool.mu);
    g_pool.release(off, len);   // goes back through give(): freed, given back after the delay
    if (!all_ok) { g_pool.give_back = false; g_pool.given.clear(); g_pool.freed_at.clear(); return; }
    const char* gi = getenv("IOSUSER_JIT_POOL_GIVE_INITIAL");
    if (gi && atoi(gi) == 0) return;
    // Never-used pages: prepare dirtied them, nothing will free them. Give them back now.
    const double g0 = probe_fp();
    const size_t before = g_pool.given_bytes;
    g_pool.give_unused();
    fprintf(stderr, "[jitprobe] initial give-back %.1f MB: footprint %.1f -> %.1f MB\n",
            (g_pool.given_bytes - before) / 1048576.0, g0, probe_fp());
}

// The governor's hooks into the guest kernel (native/main.cpp, once the kernel is up).
extern "C" void purplish_jit_governor_hooks(int (*pressure)(const char*), bool (*kill)(bool suspended_only)) {
    g_gov_pressure = pressure;
    g_gov_kill = kill;
}
