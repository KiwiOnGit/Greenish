#include "profile/profile.h"
#include "kern/kernel.h"
#include <TargetConditionals.h>
#include "kern/abi64.h"
#include "kern/host_time.h"
#include <thread>
#include <chrono>

#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstring>

#include <cerrno>
#include <chrono>
#include <cstdio>

#include "cpu/dynarmic_a32.h"
#include "kern/bootstrap.h"
#include "kern/iokit/registry.h"
#include "kern/sync.h"
#include "loader/macho.h"
#include "kern/stats.h"
#include "kern/hostio.h"
#include "host/perf.h"
#include "kern/qos.h"
namespace gfx { void y420_shadow(uint32_t id); }   // gfx/surface.cpp
#include <signal.h>
#include <pthread.h>
#include <algorithm>
#include <array>

namespace kern {

// ARM commpage (iOS 4 / 32-bit): fixed at 0x40000000 (dyld's __commpage_gettimeofday reads 0x40000040). Not mapped as guest memory: reads are
// served from here through the unmapped-read callback and each new offset is logged once.
static uint32_t kCommBase = 0x40000000;   // profile::os().comm_base, set in the Kernel constructor
static uint8_t g_commpage[0x1000];
static constexpr size_t kMaxThreads = 512;

static thread_local Thread* g_cur = nullptr;
#ifdef IOS_USER_COOPERATIVE
void Kernel::set_current(Thread* th) { g_cur = th; }   // one worker: run_slice sets it (S3)
#endif
static void kick_handler(int) {}
Thread* Kernel::current() { return g_cur; }

TraceFlag::operator bool() const {
    if (all) return true;
    static const char* only = getenv("IOSUSER_TRACE_EXE");
    if (!only || !*only) return false;
    Thread* th = Kernel::current();
    return th && th->task && th->task->exe.find(only) != std::string::npos;
}

// perf: names for the per-thread call keys (perf.h kKey*): syscall / trap / MIG names from the table
// (read-only after startup, so the perf writer may read it), wait points by their enum name.
static const Kernel* g_perf_kernel = nullptr;
static const char* perf_key_name(uint32_t key, char* buf, size_t n) {
    const Kernel* k = g_perf_kernel;
    uint32_t kind = key & 0xff000000u, v = key & 0xffffffu;
    auto find = [&](const std::map<int, const char*>& m, int id) -> const char* {
        auto it = m.find(id);
        return it == m.end() ? nullptr : it->second;
    };
    const char* s = nullptr;
    if (kind == perf::kKeyBsd) { if (k) s = find(k->table.bsd_names, (int)v); if (!s) { snprintf(buf, n, "bsd%u", v); s = buf; } }
    else if (kind == perf::kKeyTrap) { if (k) s = find(k->table.trap_names, -(int)v); if (!s) { snprintf(buf, n, "trap-%u", v); s = buf; } }
    else if (kind == perf::kKeyMig) { if (k) s = find(k->table.mig_names, (int)v); if (!s) { snprintf(buf, n, "mig%u", v); s = buf; } }
    else if (kind == perf::kKeyWait) {
        static const char* const wp[] = {"wait_other", "mach_msg_recv", "semaphore_wait", "semwait_signal", "sem_wait", "workq_park",
                                         "wait4", "sigsuspend", "thread_drain", "host_main"};
        s = v < sizeof wp / sizeof wp[0] ? wp[v] : "wait?";
    }
    return s;
}

Kernel::Kernel(Vfs& v, const SyscallTable& t, bool tr) : vfs(v), table(t), trace(tr), ipc(*this) {
    ipc.trace = tr;
    g_perf_kernel = this;
    perf::set_call_namer(perf_key_name);
#ifndef IOS_USER_COOPERATIVE
    qos::init(*this);   // R5b: host QoS raise (switches, GL present hook)
#endif
    // Unmap records name the guest thread and its syscall (for mach_msg: the MIG id sent).
    mem::GuestMem::tag_hook = [] {
        Thread* th = g_cur;
        if (!th) return (uint64_t)0;
        int32_t what = th->in_sys;
        if (what == -31 && (th->sys_r[1] & 1) && th->task && th->task->mem) what = (int32_t)th->task->mem->r32(th->sys_r[0] + 20);
        return ((uint64_t)th->tid << 32) | (uint32_t)what;
    };
    kCommBase = profile::os().comm_base;
    // Known xnu (arm) commpage fields. CPU count from the profile (A4: 1, A6: 2); kUP (0x8000) never set.
    const uint8_t ncpu = (uint8_t)profile::ncpu();
    auto w16 = [](uint32_t off, uint16_t val) { memcpy(g_commpage + off, &val, 2); };
    auto w32 = [](uint32_t off, uint32_t val) { memcpy(g_commpage + off, &val, 4); };
    memcpy(g_commpage, "commpage 32-bit", 16);  // _COMM_PAGE_SIGNATURE
    w16(0x1e, 2);           // _COMM_PAGE_VERSION
    w32(0x20, 0x0000 | (1 << 9) | (1 << 8));  // _COMM_PAGE_CPU_CAPABILITIES: kHasNeon|kHasVfp-ish
    *(g_commpage + 0x22) = ncpu;  // _COMM_PAGE_NCPUS (also kNumCPUs, bits 16-23 of the capabilities word)
    w16(0x26, 64);          // _COMM_PAGE_CACHE_LINESIZE
    if (profile::mig64()) {   // iOS 5+ (the iOS 5 commpage is still at 0x40000000)
        // iOS 5+ libdispatch sizes its allocator from these (zero made vm_map(size 0) and a crash).
        *(g_commpage + 0x24) = 12;     // _COMM_PAGE_USER_PAGE_SHIFT_32 (4 KB)
        *(g_commpage + 0x25) = 14;     // _COMM_PAGE_USER_PAGE_SHIFT_64 (16 KB)
        *(g_commpage + 0x34) = ncpu;   // _COMM_PAGE_ACTIVE_CPUS
        *(g_commpage + 0x35) = ncpu;   // _COMM_PAGE_PHYSICAL_CPUS
        *(g_commpage + 0x36) = ncpu;   // _COMM_PAGE_LOGICAL_CPUS
        *(g_commpage + 0x37) = 14;     // _COMM_PAGE_KERNEL_PAGE_SHIFT (16 KB)
        uint64_t memsz = (uint64_t)profile::physmem_mb() << 20;
        memcpy(g_commpage + 0x38, &memsz, 8);   // _COMM_PAGE_MEMORY_SIZE
        w32(0x40, profile::dev().cpu_family);   // _COMM_PAGE_CPUFAMILY
    }

    struct sigaction sa{};
    sa.sa_handler = kick_handler;   // no SA_RESTART: blocked host syscalls return EINTR
    sigaction(SIGUSR2, &sa, nullptr);
    if (const char* e = getenv("IOSUSER_PCSAMPLE")) {   // debug: every 2 s, pc of each thread of pid / exe-suffix e (A64)
        std::string want = e;
        std::thread([this, want] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                std::lock_guard<std::mutex> g(ipc.mu);
                for (auto& tp : tasks)
                    if (!tp->reaped && (std::to_string(tp->pid) == want ||
                        (tp->exe.size() >= want.size() && tp->exe.compare(tp->exe.size() - want.size(), want.size(), want) == 0)))
                        for (Thread* th : tp->threads) if (th->cpu) th->cpu->sample(tp->pid, th->tid);
            }
        }).detach();
    }
    // Each blocked waiter's description for IOSUSER_WAITDUMP only (a 16-frame guest walk + snprintf on every wait).
    if (getenv("IOSUSER_WAITDUMP")) ipc::g_wait_describe = [](char* b, size_t n) {
        Thread* t = g_cur;
        if (!t) { snprintf(b, n, "host"); return; }
        int o = snprintf(b, n, "pid %d tid %llu pc=%08x lr=%08x bt:", t->task->pid, (unsigned long long)t->tid, t->cpu->reg(15), t->cpu->reg(14));
        uint32_t fp = t->cpu->reg(7);   // r7 frame chain (iOS ARM/Thumb convention): [fp] = caller fp, [fp+4] = return address
        for (int i = 0; i < 16 && fp && o > 0 && (size_t)o + 12 < n; i++) {
            uint32_t fr[2] = {};
            if (!t->task->mem->read(fp, fr, 8)) break;
            o += snprintf(b + o, n - o, " %08x", fr[1]);
            if (fr[0] <= fp) break;
            fp = fr[0];
        }
    };
    if (const char* wd = getenv("IOSUSER_WAITDUMP")) {   // seconds list, e.g. "60,90"
        std::vector<int> secs;
        for (const char* q = wd; *q;) { secs.push_back(atoi(q)); while (*q && *q != ',') q++; if (*q) q++; }
        std::thread([this, secs] {
            int last = 0;
            for (int s : secs) {
                std::this_thread::sleep_for(std::chrono::seconds(s - last)); last = s;
                fprintf(stderr, "[waitdump] ---- t=%ds ----\n", s);
                ipc.cv.dump(stderr);
                if (getenv("IOSUSER_DUMP_THREADS")) dump_threads();   // S1: per-thread syscall / port state too
            }
        }).detach();
    }
    std::lock_guard<std::mutex> g(ipc.mu);
    host_port = ipc.new_port("host", make_host_kobject(*this, false));
    host_priv_port = ipc.new_port("host_priv", make_host_kobject(*this, true));
    clock_port = ipc.new_port("clock", make_host_kobject(*this, false));
    registry = iokit::Registry::create(*this);
    io_main_port = registry->main_port();
    bootstrap = std::make_unique<Bootstrap>(*this);
    bootstrap_port = bootstrap->port();
    timers = std::make_unique<TimerService>(*this);
}

Kernel::~Kernel() { timers.reset(); }

const char* Kernel::mig_name(int id) const {
    auto it = table.mig_names.find(id);
    return it == table.mig_names.end() ? "?" : it->second;
}

Task* Kernel::create_task(mem::GuestMem* m, const std::string& exe, Task* parent, int pid) {
    // Ipc::mu held by the caller when parent != nullptr.
    std::unique_lock<std::mutex> g(ipc.mu, std::defer_lock);
    if (!parent) g.lock();
    auto t = std::make_unique<Task>();
    if (!pid) pid = next_pid++;
    else if (pid >= next_pid) next_pid = pid + 1;
    t->pid = pid;
    t->exe = exe;
#ifndef IOS_USER_COOPERATIVE
    qos::note_exe(*t);
#endif
    t->mem = m;
    t->monitor = cpu::make_exclusive_monitor(kMaxThreads);
    t->slots.assign(kMaxThreads, false);
    t->self = ipc.new_port("task", make_task_kobject(*this, t.get()));
    t->start_ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (parent) {
        t->ppid = parent->pid;
        t->pgid = parent->pgid;
        t->cwd = parent->cwd;
        t->chroot_root = parent->chroot_root;
        t->umask = parent->umask;
        t->uid = parent->uid; t->euid = parent->euid; t->gid = parent->gid; t->egid = parent->egid;
        // XNU fork/spawn: only the special ports carry over (bootstrap, ...).
        for (int i = 0; i < 8; i++) t->special[i] = parent->special[i];
        for (int i = 0; i < 32; i++) t->sig[i] = parent->sig[i];
    } else {
        t->ppid = pid == 1 ? 0 : 1;
        t->pgid = pid;
        // TASK_BOOTSTRAP_PORT: the stand-in. launchd as pid 1 creates its own root bootstrap
        // (its children inherit that); it still sees the stand-in as its parent, which only
        // receives its forwarded log lines (417). With a null port libSystem's mach_init skips
        // the clock port and launchd's sleep() spins on clock_get_time errors.
        t->special[4] = bootstrap_port;
        for (int fd = 0; fd < 3; fd++) t->fds.install_at(fd, std::make_shared<HostFile>(fd, true));
    }
    Task* raw = t.get();
    tasks.push_back(std::move(t));
    return raw;
}

int Kernel::new_fd(int hostfd, bool cloexec, bool kq) {
    auto f = std::make_shared<HostFile>(hostfd);
    f->kqueue = kq;
    return task().fds.install(f, 0, cloexec);
}

Task* Kernel::find_task(int pid) {
    for (auto& t : tasks)
        if (t->pid == pid && !t->reaped) return t.get();
    return nullptr;
}

void sysctl_record_args(const void* mem, const std::string& path, const std::vector<std::string>& argv, const std::vector<std::string>& envp);
bool Kernel::load_image(mem::GuestMem& m, const std::string& path, const std::vector<std::string>& argv,
                        const std::vector<std::string>& envp, cpu::Context& ctx, std::string& err, std::string* exe_out) {
    loader::Image main_img, dyld_img;
    std::string guest = vfs.canonical(path, current() ? task().cwd : "/");
    // 64-bit device: an image with an arm64 slice runs as a 64-bit task (A64 Jit, kern/abi64.h).
    const bool want64 = profile::dev().arm64 && !getenv("PURPLISH_FORCE32") && loader::has_arm64_slice(vfs.resolve(guest));
    if (want64) return load_image64(m, guest, path, argv, envp, ctx, err, exe_out);
    m.is64 = false;
    m.host_loading = true;   // the loader's writes of dyld's text are not a guest store into shared code
    const bool main_ok = loader::load_macho(m, vfs.resolve(guest), main_img, err);
    const bool dyld_ok = main_ok && !main_img.dylinker.empty() && loader::load_macho(m, vfs.resolve(main_img.dylinker), dyld_img, err);
    m.host_loading = false;
    if (!main_ok) return false;
    if (main_img.dylinker.empty()) { err = "static executables not supported"; return false; }
    if (!dyld_ok) { err = "dyld: " + err; return false; }
    if (dyld_img.all_image_info) { dyld_info_addr = dyld_img.all_image_info; dyld_info_size = dyld_img.all_image_info_size; }
    {
        static std::mutex cmu;
        std::lock_guard<std::mutex> g(cmu);
        if (!cache_template) {
            cache_template = std::make_unique<mem::GuestMem>();
            std::string e2;
            // 64-bit device: 32-bit processes use the armv7s cache next to the arm64 one.
            const char* arch = profile::dev().arm64 ? "armv7s" : profile::dev().cache_arch;
            std::string cache_path = vfs.resolve(std::string("/System/Library/Caches/com.apple.dyld/dyld_shared_cache_") + arch);
            uint32_t b = loader::map_shared_cache(*cache_template, cache_path, e2, &cache_hi);
            if (!b) fprintf(stderr, "ios-user: shared cache not mapped (%s); dyld will load dylibs itself\n", e2.c_str());
            cache_lo = b;
            shared_cache_base = b;
            if (b) {
                static std::string last_cache;   // per process: the host apps boot another firmware without restarting
                if (!last_cache.empty() && last_cache != cache_path) cpu::reset_shared_code();
                last_cache = cache_path;
                cpu::set_shared_code_range(cache_lo, cache_hi);
            }
            if (b) patch_swp(*cache_template, cache_lo, cache_hi);
            if (b && !getenv("IOSUSER_REAL_MIS")) patch_mis(*cache_template, cache_path);
            cache_template->sc_private = false;   // host patches: every task gets them (not a guest store)
        }
    }
    {
        // dyld's code is translated once for every 32-bit task, in the cross-task space with the shared cache
        // (in a 60 s iOS 6 boot ~40% of all translations were dyld, recompiled in each task), as load_image64 does
        // for arm64 dyld. Only while every task maps the same dyld text at the same place; a task with another dyld
        // runs all shared code privately (sc_private). Re-recorded when the shared cache changes (firmware switch).
        // IOSUSER_JIT_SHARE_DYLD=0: off.
        static const bool on = [] { const char* e = getenv("IOSUSER_JIT_SHARE_DYLD"); return !e || atoi(e) != 0; }();
        static std::mutex dmu;
        static std::string dyld_path, dyld_cache;
        static uint32_t dyld_lo = 0, dyld_hi = 0;
        static off_t dyld_size = 0;
        static time_t dyld_mtime = 0;
        std::lock_guard<std::mutex> g(dmu);
        struct stat st = {};
        const std::string hp = vfs.resolve(main_img.dylinker);
        const std::string cache_id = cache_lo ? std::to_string(cache_lo) + ":" + std::to_string(cache_hi) + ":" + profile::os().version : "";
        const bool ok = on && cache_lo && dyld_img.text_hi && stat(hp.c_str(), &st) == 0;
        if (ok && (dyld_path.empty() || dyld_cache != cache_id)) {
            dyld_path = hp; dyld_cache = cache_id; dyld_lo = dyld_img.text_lo; dyld_hi = dyld_img.text_hi;
            dyld_size = st.st_size; dyld_mtime = st.st_mtime;
            mem::GuestMem::dl32_text_lo = dyld_lo;
            mem::GuestMem::dl32_text_hi = dyld_hi;
            cpu::set_shared_dyld_range(dyld_lo, dyld_hi);
            fprintf(stderr, "[jit] dyld text 0x%08x-0x%08x shared across tasks\n", dyld_lo, dyld_hi);
        } else if (!dyld_path.empty() && (!ok || hp != dyld_path || dyld_img.text_lo != dyld_lo || dyld_img.text_hi != dyld_hi ||
                                          st.st_size != dyld_size || st.st_mtime != dyld_mtime)) {
            fprintf(stderr, "[jit] %s: another dyld (%s): shared code translated privately\n", guest.c_str(), hp.c_str());
            m.sc_private = true;
        }
    }
    if (cache_lo) m.cow_copy_from(*cache_template, cache_lo, cache_hi - cache_lo);
    // iPhone OS 1.0 (1A543a) lockdownd: activation needs an Apple-signed record, and the hw.model "DEV" short-cut
    // (kern/sysctl.cpp) does not exist yet. With no record on disk its state function picks Unactivated (SpringBoard
    // shows "Activate iPhone"). Point that one literal load at the neighbouring "Activated" literal instead:
    // 0xa0a8 `ldreq r5, [pc, #0x33c]` (-> 0xa3ec Unactivated) becomes `ldreq r5, [pc, #0x344]` (-> 0xa3f4 Activated,
    // the literal 0xa0e0 loads). Checked against the original words; IOSUSER_NO_HACTIVATE=1 turns it off.
    if (profile::os().version[0] == '1' && guest == "/usr/libexec/lockdownd" && !getenv("IOSUSER_NO_HACTIVATE") &&
        m.r32(0xa0a8) == 0x059f533cu && m.r32(0xa0e0) == 0xe59f530cu) {
        m.w32(0xa0a8, 0x059f5344u);
        if (trace) fprintf(stderr, "[kern] lockdownd 1A543a: no activation record -> Activated\n");
    }
    // iPhone OS 2.2.1 (5H11) lockdownd: no hw.model DEV short-cut and no activation record, so its state function
    // answers "Unactivated" (lock screen "Connect to iTunes"). Its literal pool at 0xc908 holds the CFString
    // pointer of "Unactivated" (0x90700); the neighbour 0xc90c is "FactoryActivated" (0x90a70), which SpringBoard
    // treats as activated. Swap the pool word. Checked against the original words; IOSUSER_NO_HACTIVATE=1 turns it off.
    if (!strcmp(profile::os().build, "5H11") && guest == "/usr/libexec/lockdownd" && !getenv("IOSUSER_NO_HACTIVATE") &&
        m.r32(0xc908) == 0x90700u && m.r32(0xc90c) == 0x90a70u && m.r32(0xc6c0) == 0xe3a05001u &&
        m.r32(0xc564) == 0xe3560000u) {
        m.w32(0xc908, 0x90a70u);
        // r6 = "enable the brick state" for an unactivated phone: `cmp r6, #0` -> `movs r6, #0` takes the
        // "Disabling the brick state" branch (BrickState false).
        m.w32(0xc564, 0xe3b06000u);
        // The same function compares the state with that literal at 0xc6a0 and enables lockdown's "brick state"
        // (SpringBoard: lock screen "Connect to iTunes") on a match: `mov r5, #1` -> `mov r5, #0`.
        m.w32(0xc6c0, 0xe3a05000u);
        if (trace) fprintf(stderr, "[kern] lockdownd 5H11: Unactivated -> FactoryActivated\n");
    }
    const uint32_t stack_top = profile::os().usrstack, stack_size = 1 << 20;
    // apple[0] is the bare executable path as given to exec.
    uint32_t sp = loader::build_stack(m, stack_top, stack_size, main_img.mach_header, argv, envp, {path});
    sysctl_record_args(&m, path, argv, envp);   // kern.procargs / kern.procargs2 (kern/sysctl.cpp)
    ctx = cpu::Context{};
    ctx.r[13] = sp;
    ctx.r[15] = dyld_img.entry & ~1u;
    ctx.cpsr = 0x10 | ((dyld_img.entry & 1) ? 0x20 : 0);
    if (exe_out) *exe_out = guest;
    if (trace)
        fprintf(stderr, "[load] %s mh=0x%08x entry=0x%08x dyld entry=0x%08x cache=0x%08x sp=0x%08x\n", guest.c_str(), main_img.mach_header,
                main_img.entry, dyld_img.entry, cache_lo, sp);
    return true;
}

// arm64 image (64-bit device). Window offsets throughout (kern/abi64.h): main executable slid off offset 0,
// dyld at its preferred 0x120000000, the arm64 cache at 0x180000000, stack under 0x16fe00000 (xnu USRSTACK64).
bool Kernel::load_image64(mem::GuestMem& m, const std::string& guest, const std::string& path, const std::vector<std::string>& argv,
                          const std::vector<std::string>& envp, cpu::Context& ctx, std::string& err, std::string* exe_out) {
    loader::Image main_img, dyld_img;
    m.is64 = true;
    if (!loader::load_macho(m, vfs.resolve(guest), main_img, err, true, abi64::kMainSlide)) return false;
    if (!main_img.is64) { err = "arm64 slice expected"; return false; }
    if (main_img.dylinker.empty()) { err = "static executables not supported"; return false; }
    m.host_loading = true;   // the loader's writes of dyld's text (write_fault) are not a guest store into shared code
    const bool dyld_ok = loader::load_macho(m, vfs.resolve(main_img.dylinker), dyld_img, err, true);
    if (dyld_ok && dyld_img.is64 && atoi(profile::os().version) >= 13) {
        // System daemons (/sbin/, /usr/, /System/Library/) on iOS 13 use Metal (GreenishMetal.bundle) and
        // shouldn't pay dyld3's on-disk override overhead or load the GLES shim. User apps & tools
        // (/Applications/, /var/containers/, /private/tmp/, etc.) get the OpenGLES override when --gl on is active.
        const bool is_sys_daemon = guest.rfind("/sbin/", 0) == 0 || guest.rfind("/usr/", 0) == 0 ||
                                   guest.rfind("/System/Library/", 0) == 0;
        if (!is_sys_daemon || getenv("IOSUSER_GLES_OVERRIDE_ALL")) {
            struct stat ov_st = {};
            if (stat(vfs.resolve("/System/Library/Caches/com.apple.dyld/enable-dylibs-to-override-cache").c_str(), &ov_st) == 0) {
                uint32_t addr = dyld_img.mach_header + 0x2f82c;
                if (m.r32(addr) == 0x39403408u && m.r32(addr + 4) == 0x53010500u) {
                    m.protect(addr & ~0x3fffu, 0x4000, mem::R | mem::W);
                    m.w32(addr, 0x52800020u);      // mov w0, #1
                    m.w32(addr + 4, 0xd65f03c0u);  // ret
                    m.protect(addr & ~0x3fffu, 0x4000, mem::R | mem::X);
                    m.sc_private = true;
                }
            }
        }
    }
    m.host_loading = false;
    if (!dyld_ok) { err = "dyld: " + err; return false; }
    if (!dyld_img.is64) { err = "dyld: no arm64 slice"; return false; }
    {
        static std::mutex cmu;
        std::lock_guard<std::mutex> g(cmu);
        if (!cache_template64) {
            cache_template64 = std::make_unique<mem::GuestMem>();
            std::string e2;
            uint32_t b = loader::map_shared_cache(*cache_template64, vfs.resolve("/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"), e2, &cache_hi64);
            if (!b) fprintf(stderr, "ios-user: arm64 shared cache not mapped (%s); dyld will load dylibs itself\n", e2.c_str());
            if (b && atoi(profile::os().version) >= 13) {
                struct stat ov_st = {};
                if (stat(vfs.resolve("/System/Library/Caches/com.apple.dyld/enable-dylibs-to-override-cache").c_str(), &ov_st) == 0) {
                    // iOS 13 dyld3 refuses to override shared cache images on disk when cacheType==Production (1).
                    // Flip cacheType to Development (0) in our private mapping (keeping dylibsExpectedOnDisk=0)
                    // so only dylibs present in the overlay (OpenGLES.framework) override the shared cache.
                    cache_template64->protect(b, 0x4000, mem::R | mem::W);
                    uint64_t zero = 0;
                    cache_template64->write(b + 0x68, &zero, 8);
                    cache_template64->protect(b, 0x4000, mem::R | mem::X);
                }
            }
            cache_lo64 = b;
            if (b) cpu::set_shared_code_range64(abi64::kBias | b, abi64::kBias | cache_hi64);
            cache_template64->sc_private = false;
        }
    }
    {
        // dyld's code is translated once for every 64-bit task, in the cross-task space with the shared cache
        // (~450k blocks per iOS 8 boot were dyld recompiled in each task). Only while every task maps the same
        // dyld text at the same place; a task with another dyld runs all shared code privately (sc_private).
        // IOSUSER_JIT_SHARE_DYLD=0: off.
        static const bool on = [] { const char* e = getenv("IOSUSER_JIT_SHARE_DYLD"); return !e || atoi(e) != 0; }();
        static std::mutex dmu;
        static std::string dyld_path;
        static uint32_t dyld_lo = 0, dyld_hi = 0;
        static off_t dyld_size = 0;
        static time_t dyld_mtime = 0;
        std::lock_guard<std::mutex> g(dmu);
        struct stat st = {};
        const std::string hp = vfs.resolve(main_img.dylinker);
        const bool ok = on && cache_lo64 && dyld_img.text_hi && stat(hp.c_str(), &st) == 0;
        if (ok && dyld_path.empty()) {
            dyld_path = hp; dyld_lo = dyld_img.text_lo; dyld_hi = dyld_img.text_hi; dyld_size = st.st_size; dyld_mtime = st.st_mtime;
            mem::GuestMem::dl_text_lo = dyld_lo;
            mem::GuestMem::dl_text_hi = dyld_hi;
            cpu::set_shared_dyld_range64(abi64::kBias | dyld_lo, abi64::kBias | dyld_hi);
            fprintf(stderr, "[jit64] dyld text 0x%llx-0x%llx shared across tasks\n", (unsigned long long)(abi64::kBias | dyld_lo),
                    (unsigned long long)(abi64::kBias | dyld_hi));
        } else if (!dyld_path.empty() && (!ok || hp != dyld_path || dyld_img.text_lo != dyld_lo || dyld_img.text_hi != dyld_hi ||
                                          st.st_size != dyld_size || st.st_mtime != dyld_mtime)) {
            fprintf(stderr, "[jit64] %s: another dyld (%s): shared code translated privately\n", guest.c_str(), hp.c_str());
            m.sc_private = true;
        }
    }
    if (cache_lo64) m.cow_copy_from(*cache_template64, cache_lo64, cache_hi64 - cache_lo64);
    const uint32_t stack_top = abi64::kUsrStack, stack_size = 1 << 20;
    std::vector<std::string> apple = {"executable_path=" + path};
    if (atoi(profile::os().version) >= 13) {
        apple.push_back("ptr_munge=0x123456789abcdef0");
        apple.push_back("stack_guard=0x1122334455667788");
        apple.push_back("malloc_entropy=0x9a8b7c6d5e4f3a2b,0x1f2e3d4c5b6a7988");
    }
    uint32_t sp = loader::build_stack64(m, stack_top, stack_size, main_img.mach_header, argv, envp, apple);
    sysctl_record_args(&m, path, argv, envp);
    ctx = cpu::Context{};
    // iOS 13.7 (17H35) mobileactivationd: activation requires Apple-signed certificates; on dev boards
    // -[DeviceType should_hactivate] (offset 0xbe2c: `ldrb w0, [x0, #0x10]; ret`) short-circuits to FactoryActivated.
    // Checked against original words; IOSUSER_NO_HACTIVATE=1 turns it off.
    if (!strcmp(profile::os().build, "17H35") && guest == "/usr/libexec/mobileactivationd" && !getenv("IOSUSER_NO_HACTIVATE") &&
        m.r32(main_img.mach_header + 0xbe2cu) == 0x39404000u && m.r32(main_img.mach_header + 0xbe30u) == 0xd65f03c0u) {
        m.w32(main_img.mach_header + 0xbe2cu, 0x52800020u);  // mov w0, #1
        if (trace) fprintf(stderr, "[kern] mobileactivationd 17H35: should_hactivate -> YES\n");
    }
    // iOS 13.7 (17H35) Setup.app: skip activation, Wi-Fi, Quick Start, MDM/CloudConfig, Software
    // Update, SIM/cellular, Face/Touch ID, Apple Pay, Watch, and Apple ID/iCloud server panes so
    // the user can walk through Setup Assistant cleanly to the Home Screen without activating.
    if (!strcmp(profile::os().build, "17H35") && guest == "/Applications/Setup.app/Setup") {
        static const uint32_t kSkipNeedsToRun[] = {
            0x47b60u,  // ActivationController
            0x5de88u,  // ActivateUsingComputerController
            0xd11d0u,  // BuddyActivationBasebandDeadController
            0x65f50u,  // CloudConfigurationRetrievalController
            0xefadcu,  // BuddyCloudConfigController
            0xf9778u,  // BuddyCloudConfigInstallationController
            0xedbccu,  // BuddyWiFiController
            0x6d470u,  // BuddyAutoUpdateController
            0xbaf20u,  // BuddyMandatoryUpdateController
            0x87c60u,  // BuddyScreenTimeController
            0xb1724u,  // BuddySIMController
            0xbf6e0u,  // BuddySIMTransferController
            0xc1814u,  // BuddyPaymentController
            0x45298u,  // BuddyExpressWelcomeController
            0xa6190u,  // BuddyExpressRestoreController
            0x66ba8u,  // BuddyHarmonyController
            0x1d280u,  // BuddyiCloudQuotaController
            0x54004u,  // BuddyAppleIDiCloudDrivePage
            0x92cd4u,  // BuddyAppleIDFindMyPhonePage
            0xfb6f4u,  // BuddyAppleIDFMiPUpdateController
            0x214e4u,  // BuddyAppleIDPasswordChangeController
            0xa96dcu,  // BuddyWatchMigrationController
            0x34694u,  // BuddyPasscodeMesaController
            0x34904u,  // BuddyMesaEnrollmentController
            0x23eecu,  // BuddyProximityApplySettingsController
            0x90308u,  // BuddyProximityCloudController
            0xec920u,  // BuddyProximityPasscodeValidationController
            0xe82e8u,  // BuddySoftwareUpdateRestoreFlow
            0xc0bb8u,  // BuddyMultilingualFlow (blocks on languageassetd)
            0xc75bcu,  // BuddyMultilingualExpressViewController
            0x9b190u,  // BuddyGreenController
            0xa27e8u,  // RetailDiagnosticsController
            0x8e6dcu,  // BuddyTransferDataFlow
            0xb9eccu,  // BuddyMigrationFlow
            0x03578u,  // BuddyEDUAccountConfigurationSyncController
            0xa1914u,  // BuddyConfiguringMultiUserController
            0xdaa20u,  // BuddyPhoneNumberPermissionController
            0xd4860u,  // BuddyTCController
            0xe2cfcu,  // BuddyCombinedTermsController
            0xcb500u,  // BuddyCloudConfigManager cloudConfigurationDetails (blocks on profiled)
            0xcb588u,  // BuddyCloudConfigManager hasCloudConfiguration
            0xcb63cu,  // BuddyCloudConfigManager cloudConfigWantsToSkipControllerClass:
            0xcb9d4u,  // BuddyAppleIDFlow firstItem -> nil (skip Apple ID server flow)
        };
        for (uint32_t off : kSkipNeedsToRun) {
            m.w32(main_img.mach_header + off,     0x52800000u);  // mov w0, #0
            m.w32(main_img.mach_header + off + 4, 0xd65f03c0u);  // ret
        }
        // +[BFFFlow controllerNeedsToRunForClass:] (0xbc8bc): bypass BuddyCloudConfigManager
        // and BuddyDeviceManagementSupport (which hangs on dmd) and jump straight to 0xbca60.
        m.w32(main_img.mach_header + 0xbc8ecu, 0x1400005du);  // b +0x174 (0xbca60)
        // Controllers without +controllerNeedsToRun:
        // - BuddyProximitySetupController (Quick Start): return NO asynchronously in its dispatch block.
        {
            uint32_t a = main_img.mach_header + 0x65c90u;
            m.w32(a +  0, 0xf9401000u);  // ldr x0, [x0, #0x20] (completion)
            m.w32(a +  4, 0xb4000080u);  // cbz x0, +16 (ret)
            m.w32(a +  8, 0xf9400808u);  // ldr x8, [x0, #0x10] (completion->invoke)
            m.w32(a + 12, 0x52800001u);  // mov w1, #0 (NO)
            m.w32(a + 16, 0xd61f0100u);  // br  x8
            m.w32(a + 20, 0xd65f03c0u);  // ret
        }
        // - DeviceRestoreChoiceController: return NO asynchronously in its dispatch block (0x689c4).
        {
            uint32_t a = main_img.mach_header + 0x689c4u;
            m.w32(a +  0, 0xf9401400u);  // ldr x0, [x0, #0x28] (completion)
            m.w32(a +  4, 0xb4000080u);  // cbz x0, +16 (ret)
            m.w32(a +  8, 0xf9400808u);  // ldr x8, [x0, #0x10] (completion->invoke)
            m.w32(a + 12, 0x52800001u);  // mov w1, #0 (NO)
            m.w32(a + 16, 0xd61f0100u);  // br  x8
            m.w32(a + 20, 0xd65f03c0u);  // ret
        }
        // - BuddyServiceOffersController: hasServiceOffers -> NO.
        m.w32(main_img.mach_header + 0x1a2d4u, 0x52800000u);  // mov w0, #0
        // - BuddyFinishedController loadView: show the clickable "Get Started" button so Setup
        //   can be completed with a tap as well as a Home gesture.
        m.w32(main_img.mach_header + 0x5e0b8u, 0x52800020u);  // mov w0, #1 (hasHomeButton)
        // - PearlSplashController (Face ID): force supportsPearl == NO branch -> 0x91cb4.
        m.w32(main_img.mach_header + 0x91c38u, 0x1400001fu);  // b +0x7c (0x91cb4)
        // - BuddySoftwareUpdateController: take the already-completed early-exit completion(NO) path.
        m.w32(main_img.mach_header + 0xb4d3cu, 0xd503201fu);  // nop
        // - SetupController updateLanguageLocale & observer:didObserveLanguageChange:localeChange:
        //   skip language-change respring/restart, locale-change daemon teardown notifications
        //   (which cause profiled/lsd/mediaserverd to exit mid-Setup), and proximity/SIM unlock,
        //   and return YES so selecting Country/Region proceeds directly to the next pane.
        m.w32(main_img.mach_header + 0x09270u, 0xd65f03c0u);  // ret (observer:didObserveLanguageChange:localeChange:)
        m.w32(main_img.mach_header + 0x416e0u, 0xd503201fu);  // nop (+[NSLocale setLocaleAfterRegionChange:])
        m.w32(main_img.mach_header + 0x0c7bcu, 0x1400007au);  // b +0x1e8 (0x0c9a4)
        m.w32(main_img.mach_header + 0x0cb04u, 0xd503201fu);  // nop (+[NSLocale setPreferredLanguages:])
        m.w32(main_img.mach_header + 0x0cb20u, 0xd503201fu);  // nop (AppleLanguagePreferencesChangedNotification)
        m.w32(main_img.mach_header + 0x0cb3cu, 0xd503201fu);  // nop (AppleLocaleChangedNotification)
        m.w32(main_img.mach_header + 0x0cb74u, 0x14000018u);  // b +0x60  (0x0cbd4)
        m.w32(main_img.mach_header + 0x0cc30u, 0x52800020u);  // mov w0, #1 (proceed)
        if (trace) fprintf(stderr, "[kern] Setup.app 17H35: patched activation & hardware-dependent panes\n");
    }
    ctx.is64 = true;
    ctx.a64.sp = abi64::va(sp);
    ctx.a64.pc = abi64::va(dyld_img.entry);
    ctx.r[13] = sp; ctx.r[15] = dyld_img.entry;   // the uint32_t view (callers that log or test r[15])
    if (exe_out) *exe_out = guest;
    if (trace)
        fprintf(stderr, "[load64] %s mh=0x%llx entry=0x%llx dyld entry=0x%llx cache=0x%llx sp=0x%llx\n", guest.c_str(),
                (unsigned long long)abi64::va(main_img.mach_header), (unsigned long long)abi64::va(main_img.entry),
                (unsigned long long)abi64::va(dyld_img.entry), (unsigned long long)abi64::va(cache_lo64), (unsigned long long)abi64::va(sp));
    return true;
}

// Kernel hooks of a thread's Jit: syscalls, code pages, unmapped reads, faults (create_thread, exec across ABIs).
void Kernel::wire_cpu(Thread* raw, cpu::Cpu* c) {
    c->on_svc = [this](uint32_t imm) { on_svc(imm); };
    if (c->tracks_code_pages()) c->code_pages = &raw->task->code_pages;   // before it can translate anything
    else raw->task->code_filter_off.store(true);
    c->insn_sink = stats::on ? &raw->task->insns : nullptr;
    c->on_unmapped_read = [this](uint32_t a, int s, uint64_t& o) { return on_unmapped_read(a, s, o); };
    if (c->is64()) c->on_unmapped_read64 = [this](uint64_t a, int s, uint64_t& o) { return abi64::unmapped_read(*this, a, s, o); };
    cpu::Cpu* cp = c;
    c->on_fault = [this, cp](uint32_t pc, const char* what) {
        // The task is going away (exit_task halts its threads one by one): this thread dies with it. Its fault
        // must not turn a clean exit into SIGSEGV (wifiFirmwareLoader / passd: a workqueue thread ran on with a
        // syscall result that was never written back, see Kernel::bsd).
        if (task().exiting) { cp->halt(); return; }
        // A guest handler for the fault's signal gets it (xnu: exception_triage -> ux_exception ->
        // threadsignal): SIGSEGV for an unmapped address, SIGBUS for a protection failure, SIGILL
        // for an undefined instruction. The Jit halts and run_current builds the frame; the saved
        // pc is where the Jit stopped, not necessarily the faulting instruction.
        {
            Thread* th = current();
            bool data = strcmp(what, "exception") != 0 && strcmp(what, "interpreter fallback") != 0;
            int fsig = !data ? 4 /*SIGILL*/ : task().mem->is_mapped(cp->fault_addr) ? 10 /*SIGBUS*/ : 11 /*SIGSEGV*/;
            std::lock_guard<std::mutex> g(ipc.mu);
            const SigAction& sa = task().sig[fsig];
            if (th && !th->fault_sig && sa.handler > 1 && !(th->sigmask & (1u << (fsig - 1))) && !task().exiting) {
                SigInfoRec r;
                r.pid = 0; r.uid = 0;
                r.addr = data ? cp->fault_addr : pc;
                if (fsig == 11) { r.code = 1; r.exc = 1; r.fsr = 5 | (cp->fault_write ? 0x800 : 0); }       // SEGV_MAPERR, EXC_BAD_ACCESS
                else if (fsig == 10) { r.code = 2; r.exc = 1; r.fsr = 0xd | (cp->fault_write ? 0x800 : 0); }  // BUS_ADRERR
                else { r.code = 1; r.exc = 2; r.fsr = 0; }                                                     // ILL_ILLOPC, EXC_BAD_INSTRUCTION
                th->fault_sig = fsig;
                th->fault = r;
                task().siginfo[fsig] = r;
                th->sigpend_thr |= 1u << (fsig - 1);
                th->kicked = true;
                cp->halt();
                return;
            }
        }
        fprintf(stderr, "ios-user: [%d %s] guest fault (%s) at pc=0x%08x addr=0x%08x r0=%08x r1=%08x r2=%08x r3=%08x sp=%08x lr=%08x tid=%llu\n", task().pid,
                task().exe.c_str(), what, pc, cp->fault_addr, cp->reg(0), cp->reg(1), cp->reg(2), cp->reg(3), cp->reg(13), cp->reg(14),
                (unsigned long long)current()->tid);
        if (cp->is64()) {
            fprintf(stderr, "[regs64]");
            for (int i = 0; i < 29; i++) fprintf(stderr, " x%d=%llx", i, (unsigned long long)cp->xreg(i));
            fprintf(stderr, "\n");
            if (getenv("IOSUSER_FAULT_MEM"))   // debug: 64 bytes at each register that points at mapped memory
                for (int i = 0; i < 29; i++) {
                    uint64_t a = cp->xreg(i);
                    if ((uint32_t)a < 0x1000 || !task().mem->is_mapped((uint32_t)a)) continue;
                    fprintf(stderr, "[mem] x%d %llx:", i, (unsigned long long)a);
                    for (int j = 0; j < 64; j += 8)
                        if (task().mem->is_mapped((uint32_t)(a + j)))
                            fprintf(stderr, " %08x%08x", task().mem->r32((uint32_t)(a + j + 4)), task().mem->r32((uint32_t)(a + j)));
                    fprintf(stderr, "\n");
                    uint32_t p = task().mem->is_mapped((uint32_t)(a + 24)) ? task().mem->r32((uint32_t)(a + 24)) : 0;   // *(x+24)
                    if (p < 0x1000 || !task().mem->is_mapped(p)) continue;
                    fprintf(stderr, "[mem]   *(x%d+24) %x:", i, p);
                    for (int j = 0; j < 64; j += 4) if (task().mem->is_mapped(p + j)) fprintf(stderr, " %08x", task().mem->r32(p + j));
                    fprintf(stderr, "\n");
                }
            print_frames64(task(), cp->xreg(29), cp->xreg(30));
        } else print_frames(task(), cp->reg(7));
        // dyld (mapped just above the main stack, profile usrstack) halts with a trap (0xe7ffdefe) after copying its
        // error text to r0: show it.
        const uint32_t dyld_lo = profile::os().usrstack;
        if (pc >= dyld_lo && pc < dyld_lo + 0x100000 && task().mem->is_mapped(pc) && task().mem->r32(pc) == 0xe7ffdefeu && task().mem->is_mapped(cp->reg(0))) {
            std::string msg = task().mem->read_str(cp->reg(0), 512);
            fprintf(stderr, "[dyld] %s\n", msg.c_str());
        }
        uint32_t regs[6] = {cp->reg(0), cp->reg(1), cp->reg(2), cp->reg(3), cp->reg(13), pc};
        task().mem->print_unmaps(stderr, regs, 6);
        task().wait_status = 11;   // SIGSEGV
        exit_task(task(), 139, false);
    };
}

Thread* Kernel::create_thread(Task& t, bool start, std::function<void(cpu::Cpu&)> init) {
    // start == true: new host thread, caller holds ipc.mu (main.cpp, bsdthread_create, fork, spawn).
    // start == false: set up on the calling host thread, which then calls run_current().
    auto th = std::make_unique<Thread>();
    Thread* raw = th.get();
    raw->task = &t;
    raw->tid = next_tid++;
    bool got_slot = false;
    for (size_t i = 0; i < t.slots.size() && !got_slot; i++)
        if (!t.slots[i]) { t.slots[i] = true; raw->slot = i; got_slot = true; raw->own_slot = true; }
    if (!got_slot)  // shared slot: exclusive monitor loses exclusivity between those threads
        fprintf(stderr, "ios-user: [%d %s] out of exclusive monitor slots (%zu threads)\n", t.pid, t.exe.c_str(), t.threads.size());
    raw->port = ipc.new_port("thread", make_thread_kobject(*this, raw));
    raw->main = !start;
    t.threads.push_back(raw);
    static const bool thr_log = getenv("IOSUSER_THR_LOG") != nullptr;
    if (thr_log) {
        Thread* cur = current();
        fprintf(stderr, "[thr+] %d %s tid %llu by tid %llu\n", t.pid, t.exe.c_str(), (unsigned long long)raw->tid, cur ? (unsigned long long)cur->tid : 0ull);
    }
    {
        std::lock_guard<std::mutex> g(threads_mu);
        all_threads.push_back(std::move(th));
    }

    auto setup = [this, raw, init, start] {
        g_cur = raw;
        raw->hthread = pthread_self();
        std::unique_ptr<cpu::Cpu> fresh;
        cpu::Cpu* c = nullptr;
        if (start && raw->own_slot) {
            // Reuse the Jit an exited thread left on this slot. It stays in the pool (where
            // invalidate() still reaches it) until it is published below. Only this thread
            // owns the slot, and task_died cannot clear the pool while this thread is listed.
            std::lock_guard<std::mutex> g(threads_mu);
            auto& sp = raw->task->spare_cpu;
            if (raw->slot < sp.size() && sp[raw->slot].second && sp[raw->slot].first == raw->task->mem &&
                sp[raw->slot].second->is64() == raw->task->mem->is64) {
                c = sp[raw->slot].second.get();
                c->load(cpu::Context{});
                c->resume();
            }
        }
        if (!c) {
            fresh = raw->task->mem->is64 ? cpu::make_dynarmic_a64(*raw->task->mem, trace, raw->task->monitor, raw->slot)
                                         : cpu::make_dynarmic_a32(*raw->task->mem, trace, raw->task->monitor, raw->slot);
            c = fresh.get();
        }
        if (!c) {
            // No JIT code memory for this thread (pool exhausted by running code): kill only its task, as
            // an out-of-memory kill would, instead of the emulator. The thread then exits without running.
            fprintf(stderr, "[proc] pid %d (%s): no JIT code memory for a new thread; task killed\n", raw->task->pid, raw->task->exe.c_str());
            raw->task->wait_status = 9;   // SIGKILL
            exit_task(*raw->task, 137, false);
            return false;
        }
        wire_cpu(raw, c);
        for (int r = 0; r < 16; r++) c->set_reg(r, 0);
        init(*c);
        std::lock_guard<std::mutex> g(ipc.mu);
        {
            std::lock_guard<std::mutex> g2(threads_mu);
            raw->cpu = fresh ? std::move(fresh) : std::move(raw->task->spare_cpu[raw->slot].second);
        }
        if (raw->task->exiting) raw->cpu->halt();
        return true;
    };
#ifdef IOS_USER_COOPERATIVE
    // S4: no host thread. A started thread runs setup at its first slice, after the creator has
    // finished (as the native host thread does once ipc.mu is released: init may read fields the
    // creator sets after this returns, e.g. workq's box). start == false sets the Jit up now
    // (g_cur is the creator's: restore it). Either way the thread goes to the scheduler, Runnable.
    if (start) {
        raw->coop_setup = setup;
    } else {
        Thread* creator = g_cur;
        setup();
        g_cur = creator;
    }
    raw->g = coop::scheduler().create(raw, &t);
    return raw;
#endif
    if (start) {
        // Host thread for the guest thread. Not std::thread: its 512 KB default stack overflowed in dynarmic's
        // IR passes compiling a large SpringBoard block on iOS 7 (SIGBUS at Inst::GetArg entry, ~22 s into
        // boot, timing-dependent). Detached, 8 MB stack.
        auto* body = new std::function<void()>([this, raw, setup] {
            { std::lock_guard<std::mutex> g(ipc.mu); }  // the creator holds the lock until it has finished (thread port name...)
#ifdef __APPLE__
            {   // host thread name <pid>.<exe>.<tid> (Instruments, perf top threads, crash logs)
                const std::string& exe = raw->task->exe;
                size_t sl = exe.rfind('/');
                char nm[64];
                snprintf(nm, sizeof nm, "%d.%.40s.%llu", raw->task->pid, exe.c_str() + (sl == std::string::npos ? 0 : sl + 1),
                         (unsigned long long)raw->tid);
                pthread_setname_np(nm);
            }
            qos::birth(*raw);   // R5b: a raised creator does not hand its class to another task's thread
#endif
            if (setup()) run_current(*raw);
            else thread_exit(*raw);
        });
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        // 2 MB: host VA is tight on iOS (no extended-virtual-addressing) and iOS 7 runs ~500 guest threads;
        // measured use is ~30 KB per thread, the biggest frame a 64 KB buffer.
        static const size_t stack = [] {   // IOSUSER_THREAD_STACK_KB overrides (A/B, overflow hunts)
            const char* e = getenv("IOSUSER_THREAD_STACK_KB");
            size_t kb = e ? strtoul(e, nullptr, 0) : 0;
            // iOS 8 (64-bit): ~600 guest threads plus the 2x-mapped JIT pool ran the host out of VA at 2 MB
            // (pthread_create EAGAIN, 2026-12-06); 512 KB is the iOS default for secondary threads.
            // iPhone host: 512 KB for every profile. iOS 16 gives an app 7.3 GB of range with 3.9 GB of it the host
            // shared cache; ~180 guest threads at 2 MB took 369 MB and iOS 6.1.4 (iPhone 5) ran out (2026-12-11).
#if TARGET_OS_IPHONE
            return kb >= 256 ? kb << 10 : (size_t)512 << 10;
#else
            return kb >= 256 ? kb << 10 : profile::ios8plus() ? (size_t)512 << 10 : (size_t)2 << 20;
#endif
        }();
        pthread_attr_setstacksize(&attr, stack);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t pt;
        int rc = pthread_create(&pt, &attr, [](void* p) -> void* {
            std::unique_ptr<std::function<void()>> f(static_cast<std::function<void()>*>(p));
            (*f)();
            return nullptr;
        }, body);
        if (rc == EAGAIN && profile::ios8plus()) {
            // Host VA or thread limit: retry with a smaller stack, then after a pause (exiting threads free theirs).
            fprintf(stderr, "[proc] pid %d (%s): host thread create failed (EAGAIN, %zu threads in task); retrying\n",
                    t.pid, t.exe.c_str(), t.threads.size());
            pthread_attr_setstacksize(&attr, (size_t)256 << 10);
            for (int i = 0; i < 20 && rc == EAGAIN; i++) {
                if (i) usleep(50000);
                rc = pthread_create(&pt, &attr, [](void* p) -> void* {
                    std::unique_ptr<std::function<void()>> f(static_cast<std::function<void()>*>(p));
                    (*f)();
                    return nullptr;
                }, body);
            }
        }
        pthread_attr_destroy(&attr);
        if (rc != 0) { delete body; throw std::system_error(rc, std::generic_category(), "guest host thread"); }
    } else {
        setup();
    }
    return raw;
}

void Kernel::run_current(Thread& th) {
    {
    yield::Live live;   // runnable-thread count for guest yields (kern/yield.h)
    for (;;) {
        // Also before run(): a thread created (or resumed) while fork_from shares pages must not store yet.
        if (th.task->fork_gate.load()) fork_gate_wait(th);
        th.cpu->run();
        if (th.task->fork_gate.load(std::memory_order_relaxed)) fork_gate_wait(th);
        if (th.task->exiting) break;
        if (th.fault_sig) { th.cpu->resume(); deliver_signals(th); continue; }
        if (th.exec_pending) {
            th.exec_pending = false;
            if (th.cpu->is64() != th.task->mem->is64) {   // exec across ABIs (64-bit device): a Jit of the new kind
                std::unique_ptr<cpu::Cpu> nc = th.task->mem->is64 ? cpu::make_dynarmic_a64(*th.task->mem, trace, th.task->monitor, th.slot)
                                                                  : cpu::make_dynarmic_a32(*th.task->mem, trace, th.task->monitor, th.slot);
                if (!nc) { exit_task(*th.task, 137, false); break; }
                wire_cpu(&th, nc.get());
                std::lock_guard<std::mutex> g(ipc.mu);
                std::lock_guard<std::mutex> g2(threads_mu);
                th.cpu = std::move(nc);
            }
            th.cpu->clear_cache();
            th.cpu->load(th.exec_ctx);
            th.cpu->resume();
            continue;
        }
        if (th.terminate) break;  // bsdthread_terminate / workqueue exit / killed by exec
        // Halted for a signal (kick) or by a stray halt: deliver what is pending and go on.
        th.cpu->resume();
        suspend_point(th);
        deliver_signals(th);
    }
    }
    thread_exit(th);
}

void Kernel::thread_exit(Thread& th) {
    std::lock_guard<std::mutex> g(ipc.mu);
#ifdef IOS_USER_COOPERATIVE
    th.restart.abort();
    coop::drop_hold(&th);   // a thread that exits while parked kept its socket / pipe alive (peer never saw EOF)
#endif
    th.done = true;
    Task& t = *th.task;
    static const bool thr_log = getenv("IOSUSER_THR_LOG") != nullptr;
    if (thr_log)
        fprintf(stderr, "[thr-] %d %s tid %llu %s%s%s pc 0x%x lr 0x%x\n", t.pid, t.exe.c_str(), (unsigned long long)th.tid, t.exiting ? "task-exit " : "",
                th.terminate ? "terminate " : "", th.wq ? "wq " : "", th.cpu ? th.cpu->reg(15) : 0, th.cpu ? th.cpu->reg(14) : 0);
    auto& v = t.threads;
    v.erase(std::remove(v.begin(), v.end(), &th), v.end());
    {
        // Park the Jit for the next thread on this slot, or free it (code cache and all): a
        // finished thread's Jit used to live on in all_threads forever.
        std::lock_guard<std::mutex> g2(threads_mu);
        std::unique_ptr<cpu::Cpu> c = std::move(th.cpu);
        if (c && th.own_slot && !t.exiting && t.mem) {
            if (t.spare_cpu.size() < t.slots.size()) t.spare_cpu.resize(t.slots.size());
            auto& sp = t.spare_cpu[th.slot];
            if (!sp.second) sp = {t.mem, std::move(c)};
        }
        c.reset();
    }
    t.slots[th.slot] = false;
    if (th.port_dies && th.port) ipc.destroy_port(th.port);   // XNU ipc_thread_terminate
    if (v.empty() && !t.zombie) {
        if (!t.exiting.exchange(true)) t.wait_status = 0;
        task_died(t);
    }
    ipc.cv.notify_all();
}

void Kernel::exit_task(Task& t, int code, bool set_status) {
    std::lock_guard<std::mutex> g(ipc.mu);
    exit_task_locked(t, code, set_status);
}

void Kernel::exit_task_locked(Task& t, int code, bool set_status) {
    if (!t.exiting.exchange(true)) {
        t.exit_code = code;
        if (set_status) t.wait_status = (code & 0xff) << 8;
    }
    for (Thread* th : t.threads) {
        if (th->cpu) th->cpu->halt();
#ifdef IOS_USER_COOPERATIVE
        if (th != current() && th->g) coop::scheduler().wake(th->g, sched::Wake::Kick);   // S5: runs its exit in run_slice
#else
        if (th != current() && th->hthread) hostio::interrupt(th->hthread);
#endif
    }
    ipc.cv.notify_all();
    if (ipc.on_enqueue) ipc.on_enqueue(nullptr);
}

void Kernel::suspend_point(Thread& th) {
#ifndef IOS_USER_COOPERATIVE
    if (th.suspend_count <= 0) return;
    perf::WaitLabel wl(perf::kLabelSuspended);   // thread_suspend / task_suspend: not the syscall's own wait
    std::unique_lock<std::mutex> lk(ipc.mu);
    while (th.suspend_count > 0 && !th.task->exiting)
        ipc.cv.wait_key_until(lk, &th.suspend_count, std::chrono::steady_clock::now() + std::chrono::seconds(30), ipc::WaitPoint::SemwaitSignal);
#else
    (void)th;
#endif
}

void Kernel::fork_gate_wait(Thread& th) {
    std::unique_lock<std::mutex> lk(ipc.mu);
    Task& t = *th.task;
    if (t.fork_gate.load() <= 0) return;
    th.gated = true;
    ipc.cv.notify_key(&th.gated);
    while (t.fork_gate.load() > 0 && !t.exiting)
        ipc.cv.wait_key_until(lk, &t.fork_gate, std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
    th.gated = false;
}

void Kernel::fork_quiesce(Task& t, bool on) {
    std::unique_lock<std::mutex> lk(ipc.mu);
    fork_quiesce(t, on, lk);
}

void Kernel::fork_quiesce(Task& t, bool on, std::unique_lock<std::mutex>& lk) {
    Thread* me = current();
    if (!on) {
        t.fork_gate--;
        ipc.cv.notify_key(&t.fork_gate);
        return;
    }
    t.fork_gate++;
    for (Thread* th : t.threads)
        if (th != me && th->cpu) th->cpu->halt();
    // A thread in a syscall stays out of the Jit until fork_gate_wait at its end; others stop at a block end.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    for (;;) {
        Thread* busy = nullptr;
        for (Thread* th : t.threads)
            if (th != me && !th->done && !th->gated.load() && th->cpu) {
                int32_t is = th->in_sys.load();
                if (is != 0 && is != kInSysGles) continue;   // syscall: copyouts lock mem->mu, gate at its end
                busy = th; break;                             // Jit or GL call (holds host pointers): wait
            }
        if (!busy || t.exiting) return;
        if (std::chrono::steady_clock::now() >= deadline) {
            fprintf(stderr, "[proc] fork %d: tid %llu did not park (forking anyway)\n", t.pid, (unsigned long long)busy->tid);
            return;
        }
        busy->cpu->halt();
        ipc.cv.wait_key_until(lk, &busy->gated, std::chrono::steady_clock::now() + std::chrono::milliseconds(5));
    }
}

void Kernel::kick(Thread& th) {
    th.kicked = true;
    if (&th == current()) return;   // delivered at the end of this syscall
    if (th.cpu) th.cpu->halt();
#ifdef IOS_USER_COOPERATIVE
    if (th.g) coop::scheduler().wake(th.g, sched::Wake::Kick);   // S5
#else
    if (&th != current() && th.hthread) hostio::interrupt(th.hthread);
#endif
    ipc.cv.notify_all();
}

void Kernel::join_threads(Task& t) {
#ifdef IOS_USER_COOPERATIVE
    // S7: every other thread is at a slice boundary (Runnable or Parked): end them now.
    std::vector<Thread*> others;
    for (Thread* th : t.threads) if (th != current()) others.push_back(th);
    for (Thread* th : others) { if (th->g) { coop::scheduler().destroy(th->g); th->g = nullptr; } thread_exit(*th); }
    return;
#endif
    std::unique_lock<std::mutex> lk(ipc.mu);
    ipc.cv.wait_for(lk, std::chrono::seconds(2), [&] { return t.threads.empty(); }, ipc::WaitPoint::ThreadDrain);
}

void Kernel::invalidate(Task& t, uint32_t addr, uint32_t len, Inval src) {
    // PURPLISH_JIT_INVAL_FILTER=0 (Mac: IOSUSER_JIT_INVAL_FILTER=0): queue every range, as before.
    static const bool filter = [] {
        const char* e = getenv("PURPLISH_JIT_INVAL_FILTER");
        if (!e) e = getenv("IOSUSER_JIT_INVAL_FILTER");
        return !e || atoi(e) != 0;
    }();
    // No code read from the range by any Jit of the task (bits are set before each code read, and
    // the caller changed the memory before this check: cpu.h CodePages): nothing to drop, no halt.
    const bool apply = src == Inval::Exec || !filter || t.code_filter_off.load(std::memory_order_relaxed) || t.code_pages.any(addr, len);
    perf::jit_inval_request(len, (int)src, apply);   // one guest range (each Jit of the task then drops its blocks in it)
    if (t.mem && t.mem->sc_private.load(std::memory_order_relaxed)) {
        // The task stored into shared-cache code (Substrate hook): every Jit of it translates that
        // code privately from now on (the cross-task space holds the unpatched code). Idempotent per Jit.
        std::lock_guard<std::mutex> g(threads_mu);
        for (auto& th : all_threads)
            if (th->task == &t && th->cpu && !th->done) th->cpu->drop_shared_code();
        for (auto& sp : t.spare_cpu)
            if (sp.second) sp.second->drop_shared_code();
    }
    if (!apply) return;
    // dynarmic's InvalidateCacheRange is safe from other threads (it locks and halts that Jit).
    std::lock_guard<std::mutex> g(threads_mu);
    for (auto& th : all_threads)
        if (th->task == &t && th->cpu && !th->done) th->cpu->invalidate(addr, len);
    for (auto& sp : t.spare_cpu)
        if (sp.second) sp.second->invalidate(addr, len);
}

void Kernel::check_stack_unmap(Task& t, uint32_t addr, uint32_t len, const char* via) {
    if (!len) return;
    const uint64_t e = (uint64_t)addr + len;
    Thread* me = current();
    std::lock_guard<std::mutex> g(threads_mu);
    for (auto& th : all_threads) {
        if (th->task != &t || th.get() == me || th->done || th->terminate || !th->stk_hi) continue;
        if (addr >= th->stk_hi || e <= th->stk_lo) continue;
        fprintf(stderr, "[stk] %d %s: tid %llu %s [0x%x, +0x%x) frees live stack [0x%x, 0x%x) of tid %llu (pc 0x%x lr 0x%x)\n", t.pid,
                t.exe.c_str(), me ? (unsigned long long)me->tid : 0ull, via, addr, len, th->stk_lo, th->stk_hi, (unsigned long long)th->tid,
                me && me->cpu ? me->cpu->reg(15) : 0, me && me->cpu ? me->cpu->reg(14) : 0);
    }
}

bool Kernel::on_unmapped_read(uint32_t addr, int size, uint64_t& out) {
    if (addr >= kCommBase && addr + size <= kCommBase + 0x1000) {
        uint32_t off = addr - kCommBase;
        out = 0;
        memcpy(&out, g_commpage + off, size);
        std::lock_guard<std::mutex> g(comm_mu_);
        if (!commpage_logged_[off]) {
            commpage_logged_[off] = true;
            if (trace) fprintf(stderr, "[comm] read +0x%03x size %d -> 0x%llx (pc=0x%08x)\n", off, size, (unsigned long long)out, cpu().reg(15));
        }
        return true;
    }
    return false;
}

// dynarmic runs ARM SWP as a separate load and store, so it is not atomic. libSystem's
// _spin_lock / _spin_lock_try (the pthread list lock among others) are `swp r2, r1, [r0]`
// loops; with two threads a lost unlock leaves the lock held forever (both threads then
// spin in swtch_pri). Those two SWPs are rewritten to `svc #kSvcSwap`, served atomically.
//
// iOS 4 libSystem is uniprocessor code (the A4 has one core): OSMemoryBarrier is `bx lr` and
// _spin_unlock (OSSpinLockUnlock) is a plain `str r1, [r0]` with no barrier. Guest threads
// run truly in parallel on the weakly ordered arm64 host, so the unlock store could become
// visible before the critical section's own stores (and loads after it could be satisfied
// late): two threads then saw the same malloc magazine state (syslogd's tiny free-list
// checksum aborts). That store is rewritten to `svc #kSvcUnlock`, a host release store.
constexpr uint32_t kSvcSwap = 0x5a;
constexpr uint32_t kSvcUnlock = 0x5b;
constexpr uint32_t kSvcFence = 0x5c;   // OSMemoryBarrier: host fence, then return to lr
constexpr uint32_t kSvcYuvShadow = 0x5d;   // r0 = CoreSurface id: refresh its BGRA copy (patch_quartzcore2, gfx::y420_shadow)
// Address of an exported symbol of one image (path ends in image) in a 32-bit dyld shared cache file, or 0. Reads
// the image's LC_SYMTAB, whose offsets are cache file offsets (pre-iOS 8 cache layout). Thumb bit not set.
static uint32_t cache_export(const std::string& path, const char* image, const char* sym) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return 0;
    auto rd = [&](uint64_t off, void* p, size_t n) { return pread(fd, p, n, (off_t)off) == (ssize_t)n; };
    uint32_t found = 0, hdr[4];
    struct Map { uint64_t addr, size, fileoff; uint32_t maxp, initp; };
    std::vector<Map> maps;
    if (rd(16, hdr, 16) && hdr[1] > 0 && hdr[1] < 16) {
        maps.resize(hdr[1]);
        if (!rd(hdr[0], maps.data(), maps.size() * sizeof(Map))) maps.clear();
    }
    auto off = [&](uint64_t a) -> int64_t {
        for (const Map& m : maps) if (a >= m.addr && a < m.addr + m.size) return (int64_t)(a - m.addr + m.fileoff);
        return -1;
    };
    const size_t il = strlen(image), sl = strlen(sym);
    for (uint32_t i = 0; !maps.empty() && !found && i < hdr[3] && i < 4096; i++) {
        struct { uint64_t addr, mtime, inode; uint32_t pathoff, pad; } info;
        char name[512] = {};
        if (!rd(hdr[2] + 32ull * i, &info, sizeof info) || pread(fd, name, sizeof name - 1, info.pathoff) <= 0) break;
        size_t nl = strlen(name);
        if (nl < il || strcmp(name + nl - il, image) != 0) continue;
        int64_t h = off(info.addr);
        uint32_t mh[7];
        if (h < 0 || !rd((uint64_t)h, mh, sizeof mh) || mh[0] != 0xfeedfaceu) break;
        uint64_t p = (uint64_t)h + 28;
        for (uint32_t c = 0; c < mh[4] && !found; c++) {
            uint32_t lc[6];
            if (!rd(p, lc, sizeof lc) || lc[1] < 8) break;
            if (lc[0] == 2 /* LC_SYMTAB */ && lc[3] < 1000000) {
                std::vector<uint8_t> nl_(lc[3] * 12ull);
                if (!rd(lc[2], nl_.data(), nl_.size())) break;
                for (uint32_t k = 0; k < lc[3] && !found; k++) {
                    const uint8_t* e = &nl_[k * 12ull];
                    uint32_t strx, val; uint8_t type = e[4];
                    memcpy(&strx, e, 4); memcpy(&val, e + 8, 4);
                    if ((type & 0xe0) || (type & 0x0e) != 0x0e || !val) continue;   // defined, not debug
                    char s[128] = {};
                    if (pread(fd, s, std::min(sl + 1, sizeof s - 1), (off_t)lc[4] + strx) <= 0) continue;
                    if (memcmp(s, sym, sl + 1) == 0) found = val & ~1u;
                }
            }
            p += lc[1];
        }
        break;
    }
    close(fd);
    return found;
}
// No code signing here: libmis' _MISValidateSignatureAndCopyInfo (installd's signature check for
// IPA installs) becomes `movs r0,#0; cbz r2,1f; str r0,[r2]; 1: bx lr` (success, no info dict; installd copes with
// NULL info). The info pointer itself may be NULL: MISValidateSignature (what iOS 3's installd calls) passes NULL. The address is looked up in the cache's libmis export table (every OS build and device cache has its
// own); the old per-build table is the fallback. Either way the original prologue is checked first. IOSUSER_REAL_MIS=1 skips.
void Kernel::patch_mis(mem::GuestMem& m, const std::string& cache_path) {
    struct Site { const char* os; const char* arch; uint32_t addr; };
    static const Site sites[] = { {"4.2.1", "armv7", 0x314533c4}, {"6.1.3", "armv7", 0x38d8b704}, {"6.1.3", "armv7s", 0x38e28788} };
    std::vector<uint32_t> cand;
    if (uint32_t a = cache_export(cache_path, "/libmis.dylib", "_MISValidateSignatureAndCopyInfo")) cand.push_back(a);
    for (const Site& s : sites)
        if (!strcmp(s.arch, profile::dev().cache_arch) && !strcmp(s.os, profile::os().version)) cand.push_back(s.addr);
    for (uint32_t addr : cand) {
        uint32_t w[2] = {0, 0};
        if (!m.read(addr, w, 8)) continue;
        // thumb: push {r4-r7,lr}; add r7,sp,#12; push.w {r8,r10,r11}
        if (w[0] != 0xAF03B5F0u || w[1] != 0x0D00E92Du) continue;
        m.w32(addr, 0xB1022000u);       // movs r0,#0; cbz r2,+0 (to bx lr)
        m.w32(addr + 4, 0x47706010u);   // str r0,[r2]; bx lr
        if (trace) fprintf(stderr, "[kern] libmis MISValidateSignatureAndCopyInfo stubbed at 0x%08x (%s)\n", addr, profile::os().version);
        return;
    }
    if (trace) fprintf(stderr, "[kern] libmis MISValidateSignatureAndCopyInfo not stubbed (%s): installd checks signatures\n", profile::os().version);
}
// No shared cache (iPhone OS 1/2: libmis.dylib is mapped from its file, and MobileInstallation checks signatures in
// the installing process): the same stub, in Thumb-1 (armv6 has no cbz): movs r0,#0; cmp r2,#0; beq 1f; str r0,[r2];
// 1: bx lr. The address comes from the file's symbol table; the original Thumb-1 prologue is checked first.
void Kernel::patch_mis_file(mem::GuestMem& m, int hfd, uint32_t at, uint64_t file_off, uint32_t size) {
    if (getenv("IOSUSER_REAL_MIS")) return;
    uint8_t h[28];
    if (hostio::pread(hfd, h, 28, 0) != 28 || *(uint32_t*)h != 0xfeedfaceu) return;
    uint32_t ncmds = *(uint32_t*)(h + 16), sizeofcmds = *(uint32_t*)(h + 20);
    if (sizeofcmds > 65536) return;
    std::vector<uint8_t> lc(sizeofcmds);
    if (hostio::pread(hfd, lc.data(), sizeofcmds, 28) != (ssize_t)sizeofcmds) return;
    uint32_t symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
    std::vector<std::array<uint32_t, 3>> segs;   // vmaddr, vmsize, fileoff
    for (uint32_t i = 0, o = 0; i < ncmds && o + 8 <= sizeofcmds; i++) {
        uint32_t cmd = *(uint32_t*)&lc[o], sz = *(uint32_t*)&lc[o + 4];
        if (cmd == 1 && o + 40 <= sizeofcmds) segs.push_back({*(uint32_t*)&lc[o + 24], *(uint32_t*)&lc[o + 28], *(uint32_t*)&lc[o + 32]});
        if (cmd == 2 && o + 24 <= sizeofcmds) { symoff = *(uint32_t*)&lc[o + 8]; nsyms = *(uint32_t*)&lc[o + 12]; stroff = *(uint32_t*)&lc[o + 16]; strsize = *(uint32_t*)&lc[o + 20]; }
        if (!sz) break;
        o += sz;
    }
    if (!nsyms || nsyms > 100000 || strsize > (8u << 20)) return;
    std::vector<uint8_t> sy(nsyms * 12), st(strsize);
    if (hostio::pread(hfd, sy.data(), sy.size(), symoff) != (ssize_t)sy.size() || hostio::pread(hfd, st.data(), st.size(), stroff) != (ssize_t)st.size()) return;
    static const char kName[] = "_MISValidateSignatureAndCopyInfo";
    uint32_t vm = 0;
    for (uint32_t i = 0; i < nsyms && !vm; i++) {
        uint32_t nx = *(uint32_t*)&sy[i * 12];
        if (nx + sizeof kName <= strsize && !memcmp(&st[nx], kName, sizeof kName)) vm = *(uint32_t*)&sy[i * 12 + 8] & ~1u;
    }
    uint64_t fo = 0;   // the symbol's file offset, then its address in this mapping
    bool found = false;
    for (auto& s : segs)
        if (vm && vm >= s[0] && vm < s[0] + s[1]) { fo = (uint64_t)(vm - s[0]) + s[2]; found = true; break; }
    if (!found || fo < file_off || fo + 10 > file_off + size) return;
    uint32_t addr = at + (uint32_t)(fo - file_off);
    uint16_t w[5];
    // push {r4-r7,lr}; mov r6,r11; mov r5,r10; mov r4,r8; push {r4-r6}
    static const uint16_t kOrig[5] = {0xb5f0, 0x465e, 0x4655, 0x4644, 0xb470};
    if (!m.read(addr, w, 10) || memcmp(w, kOrig, 10) != 0) {
        if (trace) fprintf(stderr, "[kern] libmis MISValidateSignatureAndCopyInfo at 0x%08x: unknown prologue, not stubbed\n", addr);
        return;
    }
    static const uint16_t kStub[5] = {0x2000, 0x2a00, 0xd000, 0x6010, 0x4770};
    m.write(addr, kStub, 10);
    if (trace) fprintf(stderr, "[kern] libmis MISValidateSignatureAndCopyInfo stubbed at 0x%08x (file)\n", addr);
}
// iPhone OS 1.0 (1A543a) LayerKit renders with the MBX 2D unit (mbx2DInitialize), which is not emulated: the
// display then falls back to the software bitmap renderer (render_for_time: LKRenderBitmapRender into the
// display buffer's CoreSurface), but the render-client request (__LKXRenderClient, what UIKit's
// LKPurpleServerRenderContext asks SpringBoard for: an app's snapshot when it closes, drawn into the app's new
// 320x460 surface for the zoom-out) has no fallback, so it drew nothing and the app went black as it closed.
// Its MBX2D branch (0x30b07b00, dead without the unit) becomes the same software render:
//   cs = LKDisplayBufferGetCSBuffer(buffer); lock(cs, 3); bm = LKRenderBitmapNew(1);
//   LKRenderBitmapRender(bm, update, base(cs), bytesPerRow(cs), 32); LKRenderBitmapDestroy(bm); unlock(cs, 3)
void Kernel::patch_layerkit1(mem::GuestMem& m, uint32_t lo, uint32_t hi) {
    constexpr uint32_t kAt = 0x30b07b00, kDone = 0x30b07bd0;
    if (kAt < lo || kAt + 28 * 4 > hi) return;
    uint32_t chk[3] = {};
    if (!m.read(kAt, &chk[0], 4) || !m.read(kAt + 0x28, &chk[1], 4) || !m.read(kAt + 0x68, &chk[2], 4)) return;
    // ldr r8,[pc,#0x120]; bl _LKRenderMBX2DNew; bl _LKRenderMBX2DRenderBuffer (1A543a only)
    if (chk[0] != 0xE59F8120u || chk[1] != 0xEB000A48u || chk[2] != 0xEB0017C5u) return;
    auto bl = [](uint32_t pc, uint32_t to) { return 0xEB000000u | (((to - (pc + 8)) >> 2) & 0xFFFFFFu); };
    auto b = [](uint32_t pc, uint32_t to, uint32_t cond) { return cond | 0x0A000000u | (((to - (pc + 8)) >> 2) & 0xFFFFFFu); };
    const uint32_t GetCS = 0x30b00a48, Lock = 0x30b17880, Base = 0x30b17bf0, Bpr = 0x30b17c40, Unlock = 0x30b17970;
    const uint32_t BmNew = 0x30ad4384, BmRender = 0x30ad53d8, BmDestroy = 0x30ad43a4;
    uint32_t c[28];
    uint32_t a = kAt;
    int i = 0;
    auto put = [&](uint32_t v) { c[i++] = v; a += 4; };
    put(0xE59D000Cu);                    // ldr r0, [sp, #0xc]   (the LKDisplayBuffer)
    put(bl(a, GetCS));
    put(0xE2508000u);                    // subs r8, r0, #0
    put(b(a, kDone, 0x00000000u));       // beq done
    put(0xE3A01003u);                    // mov r1, #3
    put(bl(a, Lock));
    put(0xE1A00008u);                    // mov r0, r8
    put(bl(a, Base));
    put(0xE1A0A000u);                    // mov r10, r0
    put(0xE1A00008u);                    // mov r0, r8
    put(bl(a, Bpr));
    put(0xE1A0B000u);                    // mov r11, r0
    put(0xE3A00001u);                    // mov r0, #1
    put(bl(a, BmNew));
    put(0xE2504000u);                    // subs r4, r0, #0
    const uint32_t unlockAt = kAt + 4 * 24;
    put(b(a, unlockAt, 0x00000000u));    // beq unlock
    put(0xE3A03020u);                    // mov r3, #32
    put(0xE58D3000u);                    // str r3, [sp]
    put(0xE1A01006u);                    // mov r1, r6   (the render update)
    put(0xE1A0200Au);                    // mov r2, r10
    put(0xE1A0300Bu);                    // mov r3, r11
    put(bl(a, BmRender));
    put(0xE1A00004u);                    // mov r0, r4
    put(bl(a, BmDestroy));
    put(0xE1A00008u);                    // unlock: mov r0, r8
    put(0xE3A01003u);                    // mov r1, #3
    put(bl(a, Unlock));
    put(0xEA000000u | (((kDone - (a + 8)) >> 2) & 0xFFFFFFu));   // b done
    for (int k = 0; k < 28; k++) m.w32(kAt + 4 * k, c[k]);

    // The snapshot reaches SpringBoard's layer tree as CoreSurface contents (LKRenderSurface, object type 16:
    // +4 width, +8 height, +0x10 surface id), which only the MBX2D / GL renderers draw: _bitmap_render_layer
    // skips any contents that is not an image (type 3), so the closing app's zoom-out still showed black.
    // Its type check (0x30ad4e74) calls a helper placed over _LKRenderMBX2DNew (dead code here: its callers
    // need mbx2DInitialize): type 3 draws as before; type 16 becomes a type-3 BGRA image (format 2) in the
    // render pass's heap whose pixels are the surface's own memory (lookup, lock, base, bytes per row).
    constexpr uint32_t kHook = 0x30ad4e74, kSkip = 0x30ad532c, kHelp = 0x30b0a450;
    uint32_t h[5] = {};
    if (!m.read(kHook, h, 16) || !m.read(kHelp, &h[4], 4)) return;
    // ldr r3,[r4]; and r3,r3,#0x1f0000; cmp r3,#0x30000; bne skip; (helper) ldr r3,[pc,#0x11c]
    if (h[0] != 0xE5943000u || h[1] != 0xE203381Fu || h[2] != 0xE3530803u || h[3] != 0x1A000129u || h[4] != 0xE59F311Cu) return;
    const uint32_t Lookup = 0x30b17c20, CFRel = 0x30b16500, HeapCalloc = 0x30b0f160;
    uint32_t q[47];
    a = kHelp;
    i = 0;
    auto pq = [&](uint32_t v) { q[i++] = v; a += 4; };
    const uint32_t failAt = kHelp + 4 * 45;
    pq(0xE5943000u);                     // ldr r3, [r4]
    pq(0xE203381Fu);                     // and r3, r3, #0x1f0000
    pq(0xE3530803u);                     // cmp r3, #0x30000   (image)
    pq(0x03A00001u);                     // moveq r0, #1
    pq(0x012FFF1Eu);                     // bxeq lr
    pq(0xE3530601u);                     // cmp r3, #0x100000  (surface)
    pq(0x13A00000u);                     // movne r0, #0
    pq(0x112FFF1Eu);                     // bxne lr
    pq(0xE92D4160u);                     // push {r5, r6, r8, lr}
    pq(0xE5940010u);                     // ldr r0, [r4, #0x10]   surface id
    pq(bl(a, Lookup));
    pq(0xE2505000u);                     // subs r5, r0, #0
    pq(b(a, failAt, 0));                 // beq fail
    pq(0xE3A01003u);                     // mov r1, #3
    pq(bl(a, Lock));
    pq(0xE1A00005u);                     // mov r0, r5
    pq(bl(a, Base));
    pq(0xE1A06000u);                     // mov r6, r0
    pq(0xE1A00005u);                     // mov r0, r5
    pq(bl(a, Bpr));
    pq(0xE1A08000u);                     // mov r8, r0
    pq(0xE1A00005u);                     // mov r0, r5
    pq(0xE3A01003u);                     // mov r1, #3
    pq(bl(a, Unlock));
    pq(0xE1A00005u);                     // mov r0, r5
    pq(bl(a, CFRel));
    pq(0xE3560000u);                     // cmp r6, #0
    pq(b(a, failAt, 0));                 // beq fail
    pq(0xE51701ACu);                     // ldr r0, [r7, #-0x1ac]   render state
    pq(0xE5900004u);                     // ldr r0, [r0, #4]         its heap
    pq(0xE3A01020u);                     // mov r1, #32
    pq(bl(a, HeapCalloc));
    pq(0xE3500000u);                     // cmp r0, #0
    pq(b(a, failAt, 0));                 // beq fail
    pq(0xE5943004u);                     // ldr r3, [r4, #4]   width
    pq(0xE5803004u);                     // str r3, [r0, #4]
    pq(0xE5943008u);                     // ldr r3, [r4, #8]   height
    pq(0xE5803008u);                     // str r3, [r0, #8]
    pq(0xE5806010u);                     // str r6, [r0, #0x10]  pixels
    pq(0xE5808018u);                     // str r8, [r0, #0x18]  bytes per row
    pq(0xE3A03823u);                     // mov r3, #0x230000   type 3, format 1
    pq(0xE5803000u);                     // str r3, [r0]
    pq(0xE1A04000u);                     // mov r4, r0
    pq(0xE3A00001u);                     // mov r0, #1
    pq(0xE8BD8160u);                     // pop {r5, r6, r8, pc}
    pq(0xE3A00000u);                     // fail: mov r0, #0
    pq(0xE8BD8160u);                     // pop {r5, r6, r8, pc}
    for (int k = 0; k < 47; k++) m.w32(kHelp + 4 * k, q[k]);
    m.w32(kHook, bl(kHook, kHelp));
    m.w32(kHook + 4, 0xE3500000u);       // cmp r0, #0
    m.w32(kHook + 8, b(kHook + 8, kSkip, 0));   // beq skip
    m.w32(kHook + 12, 0xE1A00000u);      // nop
    if (trace) fprintf(stderr, "[kern] LayerKit 1A543a: software render-client fallback, surface contents in the bitmap renderer\n");
}
// iPhone OS 2.x (5A347, 5H11) QuartzCore draws with the software renderer here (CA_ENABLE_MBX2D=0, kern/proc.cpp). When
// an app closes, UIKit renders its window into a CoreSurface (CARenderServerRenderClient) and shows that as layer
// contents (render image type 16, +4 width, +8 height, +0x14 surface id) for the zoom-out. Only the MBX2D
// renderer samples type 16: sw_context::retain_image gives it no pixel data, so draw_elements falls back to its
// untextured sampler and the app zoomed out as a white rectangle. The type-16 branch's exit (5A347 0x31ed9270,
// 5H11 0x31e27f74; same code, layout and callee offsets in both builds, only the image base moved) now jumps to a helper placed over blit_persp (MBX2D-only code, dead here) that, once per ogl_image, sets its data
// (+8) to a type-3 image (CARenderImageNew, format 1 = BGRA) over the surface's own memory: lookup, lock, base,
// bytes per row, held by a data reference as for type 3; the image's release callback unlocks and releases the surface. Checked against the original words;
// IOSUSER_NO_QCPATCH=1 turns it off.
void Kernel::patch_quartzcore2(mem::GuestMem& m, uint32_t lo, uint32_t hi) {
    struct Addrs { const char* build; uint32_t hook, back, help, lookup, lock, unlock, base, bpr, cfrel, image_new, retain_data, release; };
    static const Addrs kTab[] = {
        // sw_context::retain_image type-16 exit, its join, blit_persp; CoreSurfaceBuffer{Lookup,Lock,Unlock,
        // GetBaseAddress,GetBytesPerRow} and CFRelease stubs; CARenderImageNew, CARenderImageRetainData, CARenderRelease
        {"5A347", 0x31ed9270, 0x31ed9284, 0x31ee57ec, 0x31ef5090, 0x31ef5080, 0x31ef50b0, 0x31ef5000, 0x31ef5010,
         0x31ef43a0, 0x31e8ec90, 0x31e9149c, 0x31e8b4cc},
        {"5H11", 0x31e27f74, 0x31e27f88, 0x31e34530, 0x31e440b4, 0x31e440a4, 0x31e440d4, 0x31e44024, 0x31e44034,
         0x31e433c4, 0x31ddd7b8, 0x31ddffc4, 0x31dd9ff4},
    };
    const Addrs* t = nullptr;
    for (const Addrs& e : kTab) if (!strcmp(profile::os().build, e.build)) t = &e;
    if (!t) return;
    const uint32_t kHook = t->hook, kBack = t->back, kHelp = t->help;
    if (kHook < lo || kHelp + 58 * 4 > hi || getenv("IOSUSER_NO_QCPATCH")) return;
    uint32_t chk[4] = {};
    if (!m.read(kHook - 0x38, &chk[0], 4) || !m.read(kHook, &chk[1], 4) || !m.read(kBack, &chk[2], 4) || !m.read(kHelp, &chk[3], 4)) return;
    // ldr r3,[r4] (type-16 branch); b 0x31ed9284; mov r0,r4; push {r4,r5,r7,lr} (blit_persp)
    if (chk[0] != 0xE5943000u || chk[1] != 0xEA000003u || chk[2] != 0xE1A00004u || chk[3] != 0xE92D40B0u) return;
    auto bl = [](uint32_t pc, uint32_t to) { return 0xEB000000u | (((to - (pc + 8)) >> 2) & 0xFFFFFFu); };
    auto b = [](uint32_t pc, uint32_t to, uint32_t cond) { return cond | 0x0A000000u | (((to - (pc + 8)) >> 2) & 0xFFFFFFu); };
    const uint32_t Lookup = t->lookup, Lock = t->lock, Unlock = t->unlock, Base = t->base, Bpr = t->bpr;
    const uint32_t CFRel = t->cfrel, ImageNew = t->image_new, RetainData = t->retain_data, Release = t->release;
    constexpr uint32_t AL = 0xE0000000u, NE = 0x10000000u, EQ = 0x00000000u;
    constexpr int kN = 58;   // blit_persp holds 92 words
    const uint32_t relAt = kHelp + 4 * 42, relOnlyAt = kHelp + 4 * 45, outAt = kHelp + 4 * 47, doneAt = kHelp + 4 * 49,
                   cbAt = kHelp + 4 * 50;
    uint32_t c[kN];
    uint32_t a = kHelp;
    int i = 0;
    auto put = [&](uint32_t v) { c[i++] = v; a += 4; };
    put(0xE5940014u);                    // ldr r0, [r4, #0x14]  surface id
    put(0xEF00005Du);                    // svc #0x5d            a y420 movie frame: host refreshes its BGRA copy
    put(0xE5953008u);                    // ldr r3, [r5, #8]     data already made
    put(0xE3530000u);                    // cmp r3, #0
    put(b(a, doneAt, NE));               // bne done
    put(0xE92D4570u);                    // push {r4, r5, r6, r8, r10, lr}
    put(0xE24DD010u);                    // sub sp, sp, #16
    put(0xE5940014u);                    // ldr r0, [r4, #0x14]  surface id
    put(bl(a, Lookup));
    put(0xE2506000u);                    // subs r6, r0, #0
    put(b(a, outAt, EQ));                // beq out
    put(0xE3A01001u);                    // mov r1, #1
    put(bl(a, Lock));
    put(0xE3500000u);                    // cmp r0, #0
    put(b(a, relOnlyAt, NE));            // bne relonly
    put(0xE1A00006u);                    // mov r0, r6
    put(bl(a, Base));
    put(0xE1A08000u);                    // mov r8, r0
    put(0xE1A00006u);                    // mov r0, r6
    put(bl(a, Bpr));
    put(0xE1A0A000u);                    // mov r10, r0
    put(0xE5943004u);                    // ldr r3, [r4, #4]     width
    put(0xE15A0103u);                    // cmp r10, r3, lsl #2  fewer bytes per row than BGRA: planar y420
    put(0xB2888601u);                    // addlt r8, r8, #0x100000   its BGRA copy (gfx::kYuvShadowOff)
    put(0xB1A0A103u);                    // movlt r10, r3, lsl #2
    put(0xE58DA000u);                    // str r10, [sp]        bytes per row
    put(0xE28F3000u | ((cbAt - (a + 8)) & 0xFFu));   // add r3, pc, #cb
    put(0xE58D3004u);                    // str r3, [sp, #4]     release callback
    put(0xE58D6008u);                    // str r6, [sp, #8]     its info: the surface
    put(0xE3A00001u);                    // mov r0, #1           BGRA
    put(0xE5941004u);                    // ldr r1, [r4, #4]     width
    put(0xE5942008u);                    // ldr r2, [r4, #8]     height
    put(0xE1A03008u);                    // mov r3, r8           pixels
    put(bl(a, ImageNew));
    put(0xE3500000u);                    // cmp r0, #0
    put(b(a, relAt, EQ));                // beq rel
    put(0xE1A08000u);                    // mov r8, r0
    put(bl(a, RetainData));              // the ogl_image's data reference (dropped by CARenderImageReleaseData)
    put(0xE1A00008u);                    // mov r0, r8
    put(bl(a, Release));                 // drop CARenderImageNew's object reference
    put(0xE5858008u);                    // str r8, [r5, #8]
    put(b(a, outAt, AL));                // b out
    put(0xE1A00006u);                    // rel: mov r0, r6
    put(0xE3A01001u);                    // mov r1, #1
    put(bl(a, Unlock));
    put(0xE1A00006u);                    // relonly: mov r0, r6
    put(bl(a, CFRel));
    put(0xE28DD010u);                    // out: add sp, sp, #16
    put(0xE8BD4570u);                    // pop {r4, r5, r6, r8, r10, lr}
    put(b(a, kBack, AL));                // done: b back
    put(0xE92D4010u);                    // cb(data, info): push {r4, lr}
    put(0xE1A04001u);                    // mov r4, r1
    put(0xE1A00001u);                    // mov r0, r1
    put(0xE3A01001u);                    // mov r1, #1
    put(bl(a, Unlock));
    put(0xE1A00004u);                    // mov r0, r4
    put(bl(a, CFRel));
    put(0xE8BD8010u);                    // pop {r4, pc}
    if (i != kN || a != kHelp + kN * 4) return;
    for (int k = 0; k < kN; k++) m.w32(kHelp + 4 * k, c[k]);
    m.w32(kHook, b(kHook, kHelp, AL));
    if (trace) fprintf(stderr, "[kern] QuartzCore %s: CoreSurface contents as images in the software renderer\n", t->build);
}
void Kernel::patch_swp(mem::GuestMem& m, uint32_t lo, uint32_t hi) {
    int n = 0, u = 0, f = 0;
    static thread_local uint32_t win[(mem::kPageSize + 48) / 4];
    uint32_t win_a = 0;
    for (uint64_t a = lo; a + 12 <= hi; a += 4) {
        if (!m.is_mapped((uint32_t)a)) { a = (a | mem::kPageMask); continue; }
        // Words a .. a+44 through the checked API (a soft MMU has no contiguous host view);
        // a page's words are fetched once (win), patched words are written back via w32.
        if (a == lo || (a & ~(uint64_t)mem::kPageMask) != (win_a & ~mem::kPageMask)) {
            win_a = (uint32_t)a;
            memset(win, 0, sizeof win);
            uint32_t pend = (uint32_t)((a | mem::kPageMask) + 1);
            m.read(win_a, win, pend - win_a);
            if (m.is_mapped(pend)) m.read(pend, (uint8_t*)win + (pend - win_a), 48);
        }
        uint32_t* w = win + (a - win_a) / 4;
        auto put = [&](uint32_t o, uint32_t v) { w[o] = v; m.w32((uint32_t)a + 4 * o, v); };
        // _OSMemoryBarrier: `bx lr`, directly followed by _OSAtomicEnqueue (ldrex r3,[r0] / str r3,[r1,r2]).
        // iOS 3 (7E18): followed by _OSAtomicAdd64 instead (push {r4,r5,r8,r9,lr} / ldrexd r4,[r2]).
        if (w[0] == 0xE12FFF1Eu && ((w[1] == 0xE1903F9Fu && w[2] == 0xE7813002u) || (w[1] == 0xE92D4330u && w[2] == 0xE1B24F9Fu))) {
            put(0, 0xEF000000u | kSvcFence);
            f++;
        }
        if (w[0] == 0xE1002091u && (w[1] == 0xE3520000u /* cmp r2,#0 */ || w[1] == 0xE1C10002u /* bic r0,r1,r2 */)) {
            put(0, 0xEF000000u | kSvcSwap);
            n++;
            // _spin_unlock follows _spin_lock_try: mov r1,#0 / str r1,[r0] / bx lr.
            if (w[1] == 0xE1C10002u)
                for (uint32_t o = 1; o < 8 && a + 4 * (o + 3) <= hi; o++)
                    if (w[o] == 0xE3A01000u && w[o + 1] == 0xE5801000u && w[o + 2] == 0xE12FFF1Eu) {
                        put(o + 1, 0xEF000000u | kSvcUnlock);
                        u++;
                        break;
                    }
        }
    }
    const auto& po = profile::os();   // expected counts per OS build (profile/)
    if (trace || n != po.swp_sites || u != po.spin_unlock_sites || f != po.membarrier_sites)
        fprintf(stderr, "[kern] patched %d SWP spin-lock sites, %d spin-unlock, %d OSMemoryBarrier in 0x%x-0x%x\n", n, u, f, lo, hi);
}

// Debug: IOSUSER_BKPT="<exe substring>:<hex addr>[,<hex addr>...][;...]" arms one-shot breakpoints on
// instructions (ARM, or Thumb with a 't' prefix) of a matching executable after execve or posix_spawn. A hit logs r0-r3, sp, lr, then puts the
// original word back and re-runs it (each address reports once per process).
// IOSUSER_BKPT_AFTER=<seconds>: arm at the task's first syscall after that much emulator uptime.
constexpr uint32_t kSvcBkpt = 0x5e;
static const auto g_boot = std::chrono::steady_clock::now();
void Kernel::arm_breakpoints(Task& t) {
    static const char* spec = getenv("IOSUSER_BKPT");
    if (!spec) return;
    static const double after = getenv("IOSUSER_BKPT_AFTER") ? atof(getenv("IOSUSER_BKPT_AFTER")) : 0;
    if (after > 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - g_boot).count() < after) {
        t.bkpt_deferred = true;
        return;
    }
    t.bkpt_deferred = false;
    std::string s = spec;
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find(';', p);
        std::string one = s.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? s.size() : e + 1;
        size_t colon = one.find(':');
        if (colon == std::string::npos || t.exe.find(one.substr(0, colon)) == std::string::npos) continue;
        std::string addrs = one.substr(colon + 1);
        for (size_t q = 0; q < addrs.size();) {
            size_t c = addrs.find(',', q);
            std::string tok = addrs.substr(q, c == std::string::npos ? std::string::npos : c - q);
            q = c == std::string::npos ? addrs.size() : c + 1;
            // "t<addr>": Thumb one-shot; "p<addr>": Thumb tracepoint that stays armed (the instruction there must be a
            // 16-bit push, which the hit handler performs itself), so every call is logged.
            // "a<addr>": ARM tracepoint that stays armed (the instruction there must be stmdb sp!, {...}).
            // "<p|t|a><maplen>+<off>": relative to a plug-in whose load address moves (see Task::bkpt_rel).
            if (size_t plus = tok.find('+'); plus != std::string::npos && !tok.empty() && strchr("pta", tok[0])) {
                t.bkpt_rel.push_back({(uint32_t)strtoul(tok.c_str() + 1, nullptr, 16), (uint32_t)strtoul(tok.c_str() + plus + 1, nullptr, 16), tok[0]});
                t.bkpt_pending.push_back(0);   // keeps sys_mmap calling rearm_breakpoints
                continue;
            }
            bool armtp = !tok.empty() && tok[0] == 'a';
            bool persist = !tok.empty() && (tok[0] == 'p' || armtp);
            bool thumb = !tok.empty() && (tok[0] == 't' || tok[0] == 'p');
            uint32_t a = (uint32_t)strtoul(tok.c_str() + ((thumb || armtp) ? 1 : 0), nullptr, 16);
            if (persist) t.tracepts.insert(a);
            if (a & (thumb ? 1 : 3)) { fprintf(stderr, "[bkpt] %d: 0x%08x misaligned\n", t.pid, a); continue; }
            if (!t.mem->is_mapped(a)) {   // e.g. a plug-in dlopen()ed later: armed when an executable file mapping covers it
                t.bkpt_pending.push_back(a | (thumb ? 0x80000000u : 0));
                fprintf(stderr, "[bkpt] %d: 0x%08x not mapped yet (pending)\n", t.pid, a);
                continue;
            }
            arm_one(t, a, thumb);
        }
    }
}

void Kernel::arm_one(Task& t, uint32_t a, bool thumb) {
    if (thumb) {
        uint16_t h = 0;
        t.mem->read(a, &h, 2);
        t.bkpts.push_back({a | 0x80000000u, h});
        uint16_t nh = (uint16_t)(0xDF00u | kSvcBkpt);
        t.mem->write(a, &nh, 2);
        invalidate(t, a, 2);
    } else {
        uint32_t w = 0;
        t.mem->read(a, &w, 4);
        t.bkpts.push_back({a, w});
        uint32_t nw = 0xEF000000u | kSvcBkpt;
        t.mem->write(a, &nw, 4);
        invalidate(t, a, 4);
    }
    fprintf(stderr, "[bkpt] %d %s: armed 0x%08x\n", t.pid, t.exe.c_str(), a);
}

// A file mapping replaced [lo, hi): arm pending breakpoints there, and re-arm armed ones whose
// patch the mapping overwrote.
void Kernel::rearm_breakpoints(Task& t, uint32_t lo, uint32_t hi) {
    std::vector<uint32_t> todo;
    for (auto it = t.bkpt_rel.begin(); it != t.bkpt_rel.end();) {
        if (hi - lo != it->len) { ++it; continue; }
        const uint32_t a = lo + it->off;
        fprintf(stderr, "[bkpt] %d: 0x%08x (mapping 0x%08x + 0x%x)\n", t.pid, a, lo, it->off);
        if (it->kind != 't') t.tracepts.insert(a);
        if (it->kind == 'a') arm_one(t, a, false); else arm_one(t, a, true);
        it = t.bkpt_rel.erase(it);
    }
    for (auto it = t.bkpt_pending.begin(); it != t.bkpt_pending.end();) {
        uint32_t a = *it & 0x7fffffffu;
        if (a >= lo && a < hi && t.mem->is_mapped(a)) { todo.push_back(*it); it = t.bkpt_pending.erase(it); } else ++it;
    }
    for (auto it = t.bkpts.begin(); it != t.bkpts.end();) {
        uint32_t a = it->first & 0x7fffffffu;
        if (a >= lo && a < hi) {
            // Patch still there (mapping did not overwrite it): keep the saved original.
            const bool th = it->first & 0x80000000u;
            uint32_t cur = 0;
            t.mem->read(a, &cur, th ? 2 : 4);
            if (cur == (th ? (0xDF00u | kSvcBkpt) : (0xEF000000u | kSvcBkpt))) { ++it; continue; }
            todo.push_back(it->first); it = t.bkpts.erase(it);
        } else ++it;
    }
    for (uint32_t x : todo) arm_one(t, x & 0x7fffffffu, x & 0x80000000u);
}

// Diagnostic, off by default. PURPLISH_SYSCALL_LR (Mac: IOSUSER_SYSCALL_LR) = comma list of BSD syscall
// numbers: count each call by its guest caller chain (lr, then two r7 frame links), per process; optional
// PURPLISH_SYSCALL_LR_EXE = exe substring. Every 5 s the top 12 chains go to stderr as [sys-lr].
static std::vector<int> g_slr_nums;
static const char* g_slr_exe = nullptr;
static bool syscall_lr_on() {
    static const bool on = [] {
        const char* e = getenv("PURPLISH_SYSCALL_LR");
        if (!e) e = getenv("IOSUSER_SYSCALL_LR");
        if (!e || !*e) return false;
        for (char* q = const_cast<char*>(e); *q;) { g_slr_nums.push_back((int)strtol(q, &q, 10)); while (*q == ',') q++; }
        g_slr_exe = getenv("PURPLISH_SYSCALL_LR_EXE");
        if (!g_slr_exe) g_slr_exe = getenv("IOSUSER_SYSCALL_LR_EXE");
        return !g_slr_nums.empty();
    }();
    return on;
}
static void syscall_lr_note(Kernel& k, cpu::Cpu& c, int num) {
    if (std::find(g_slr_nums.begin(), g_slr_nums.end(), num) == g_slr_nums.end()) return;
    Task& t = k.task();
    if (g_slr_exe && *g_slr_exe && t.exe.find(g_slr_exe) == std::string::npos) return;
    struct Key { int pid, num; uint32_t a, b, d; bool operator<(const Key& o) const {
        return std::tie(pid, num, a, b, d) < std::tie(o.pid, o.num, o.a, o.b, o.d); } };
    static std::mutex mu;
    static std::map<Key, uint64_t> counts;
    static uint64_t last_ns;
    mem::GuestMem& m = *t.mem;
    uint32_t fp = c.reg(7), b = 0, d = 0;
    if (!(fp & 3) && fp && m.is_mapped(fp) && m.is_mapped(fp + 4)) {
        b = m.r32(fp + 4);
        uint32_t fp2 = m.r32(fp);
        if (!(fp2 & 3) && fp2 && m.is_mapped(fp2) && m.is_mapped(fp2 + 4)) d = m.r32(fp2 + 4);
    }
    std::lock_guard<std::mutex> g(mu);
    counts[{t.pid, num, c.reg(14), b, d}]++;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now - last_ns < 5000000000ull) return;
    last_ns = now;
    std::vector<std::pair<uint64_t, Key>> v;
    for (auto& [key, n] : counts) v.push_back({n, key});
    std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.first > y.first; });
    for (size_t i = 0; i < v.size() && i < 12; i++)
        fprintf(stderr, "[sys-lr] t=%.1f pid %d sys %d n=%llu lr=0x%08x 0x%08x 0x%08x\n", now / 1e9, v[i].second.pid,
                v[i].second.num, (unsigned long long)v[i].first, v[i].second.a, v[i].second.b, v[i].second.d);
    counts.clear();
}

void Kernel::on_svc(uint32_t imm) {
    cpu::Cpu& c = cpu();
    if (imm == kSvcBkpt) {
        uint32_t pc = c.reg(15), at = 0;
        Task& t = task();
        for (auto it = t.bkpts.begin(); it != t.bkpts.end(); ++it) {
            bool thumb = it->first & 0x80000000u;
            uint32_t a = it->first & 0x7fffffffu;
            if (a != pc && a != pc - (thumb ? 2 : 4)) continue;
            if (t.tracepts.count(a)) continue;   // handled below, stays armed
            at = a;
            if (thumb) { uint16_t v16 = (uint16_t)it->second; mem().write(at, &v16, 2); }
            else { uint32_t v32 = it->second; mem().write(at, &v32, 4); }
            t.bkpts.erase(it);
            break;
        }
        if (!at) {
            uint32_t aa = pc - 4;
            auto ia = std::find_if(t.bkpts.begin(), t.bkpts.end(), [&](auto& b) { return b.first == aa; });
            if (ia != t.bkpts.end() && t.tracepts.count(aa) && (ia->second & 0xffff0000u) == 0xe92d0000u) {
                // ARM tracepoint: log, then do the original stmdb sp!, {regs} and continue after it.
                uint32_t ins = ia->second;
                fprintf(stderr, "[tp] %.6f %d t%llu 0x%08x lr=%08x r0=%08x r1=%08x r2=%08x r3=%08x\n",
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_boot).count(), t.pid, (unsigned long long)thread().tid, aa, c.reg(14), c.reg(0), c.reg(1), c.reg(2), c.reg(3));
                if (getenv("IOSUSER_TP_DUMP") && mem().is_mapped(c.reg(0)) && mem().is_mapped(c.reg(0) + 95)) {   // 96 bytes at r0
                    fprintf(stderr, "[tp]   [r0]:");
                    for (int i = 0; i < 24; i++) fprintf(stderr, " %08x", mem().r32(c.reg(0) + 4 * (uint32_t)i));
                    fprintf(stderr, "\n");
                }
                if (getenv("IOSUSER_TP_DUMP"))   // first 16 bytes at r1-r3 (e.g. an AudioObjectPropertyAddress)
                    for (int r = 1; r <= 3; r++)
                        if (mem().is_mapped(c.reg(r)) && mem().is_mapped(c.reg(r) + 15))
                            fprintf(stderr, "[tp]   [r%d]: %08x %08x %08x %08x\n", r, mem().r32(c.reg(r)), mem().r32(c.reg(r) + 4),
                                    mem().r32(c.reg(r) + 8), mem().r32(c.reg(r) + 12));
                std::vector<uint32_t> regs;
                for (int r = 0; r < 16; r++) if (ins & (1u << r)) regs.push_back(c.reg(r));
                uint32_t sp = c.reg(13) - 4 * (uint32_t)regs.size();
                for (size_t i = 0; i < regs.size(); i++) mem().w32(sp + 4 * (uint32_t)i, regs[i]);
                c.set_reg(13, sp);
                c.set_reg(15, aa + 4);
                return;
            }
            uint32_t a = pc - 2;
            auto it = std::find_if(t.bkpts.begin(), t.bkpts.end(), [&](auto& b) { return b.first == (a | 0x80000000u); });
            if (it != t.bkpts.end() && t.tracepts.count(a) && (it->second & 0xfe00u) == 0xb400u) {
                // Tracepoint: log, then do the original 16-bit push {regs[, lr]} and continue after it.
                uint16_t ins = (uint16_t)it->second;
                fprintf(stderr, "[tp] %.6f %d t%llu 0x%08x lr=%08x r0=%08x r1=%08x r2=%08x r3=%08x\n",
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_boot).count(), t.pid, (unsigned long long)thread().tid, a, c.reg(14), c.reg(0), c.reg(1), c.reg(2), c.reg(3));
                if (getenv("IOSUSER_TP_STR")) {   // printable bytes at r0-r3 (e.g. inline CFString names)
                    int n = atoi(getenv("IOSUSER_TP_STR"));   // IOSUSER_TP_STR=<bytes> (1 or less: 48)
                    if (n <= 1) n = 48;
                    if (n > 1024) n = 1024;
                    for (int r = 0; r < 4; r++) {
                        uint32_t p = c.reg(r);
                        if (!p || !mem().is_mapped(p) || !mem().is_mapped(p + (uint32_t)n - 1)) continue;
                        std::string buf((size_t)n, '.');
                        std::string qb = mem().read_str(p, (size_t)n);
                        const uint8_t* q = (const uint8_t*)qb.data();
                        for (int i = 0; i < n; i++) if (q[i] >= 32 && q[i] < 127) buf[(size_t)i] = (char)q[i];
                        fprintf(stderr, "[tp]   r%d: %s\n", r, buf.c_str());
                    }
                }
                if (const char* td = getenv("IOSUSER_TP_DUMP")) {   // IOSUSER_TP_DUMP=<hex digits>: per register named, 64 bytes at its pointer plus 64 bytes around its [+12] pointer
                    for (const char* q = td; *q; q++) {
                        int rn = (*q >= 'a') ? *q - 'a' + 10 : *q - '0';
                        uint32_t p = c.reg(rn & 15);
                        if (!(p && mem().is_mapped(p) && mem().is_mapped(p + 63))) continue;
                        fprintf(stderr, "[tp]   r%d dump:", rn);
                        for (int i = 0; i < 16; i++) { uint32_t v; v = mem().r32(p + 4 * i); fprintf(stderr, " %08x", v); }
                        uint32_t cur; cur = mem().r32(p + 12);
                        if (cur && mem().is_mapped(cur - 16) && mem().is_mapped(cur + 47)) {
                            fprintf(stderr, "\n[tp]   r%d cur-16:", rn);
                            for (int i = 0; i < 64; i++) fprintf(stderr, " %02x", (unsigned)mem().read_str(cur - 16 + (uint32_t)i, 1)[0]);
                        }
                        fprintf(stderr, "\n");
                    }
                }
                std::vector<uint32_t> regs;
                for (int r = 0; r < 8; r++) if (ins & (1u << r)) regs.push_back(c.reg(r));
                if (ins & 0x100u) regs.push_back(c.reg(14));
                uint32_t sp = c.reg(13) - 4 * (uint32_t)regs.size();
                for (size_t i = 0; i < regs.size(); i++) mem().w32(sp + 4 * (uint32_t)i, regs[i]);
                c.set_reg(13, sp);
                c.set_reg(15, a + 2);
                return;
            }
            fprintf(stderr, "[bkpt] stray svc 0x5e at pc=0x%08x\n", pc); stop(128 + 5); return;
        }
        fprintf(stderr, "[bkpt] %d hit 0x%08x tid %llu r0=%08x r1=%08x r2=%08x r3=%08x sp=%08x lr=%08x r4=%08x r5=%08x\n", t.pid, at,
                (unsigned long long)thread().tid, c.reg(0), c.reg(1), c.reg(2), c.reg(3), c.reg(13), c.reg(14), c.reg(4), c.reg(5));
        print_frames(t, c.reg(7));   // r7 frame chain (lr, image offsets outside the cache)
        // IOSUSER_BKPT_DUMP: 96 bytes at r0, or at r<IOSUSER_BKPT_DUMP_REG> + IOSUSER_BKPT_DUMP_OFF (e.g. an ivar of self).
        static const int dreg = getenv("IOSUSER_BKPT_DUMP_REG") ? atoi(getenv("IOSUSER_BKPT_DUMP_REG")) & 15 : 0;
        static const uint32_t doff = getenv("IOSUSER_BKPT_DUMP_OFF") ? (uint32_t)strtoul(getenv("IOSUSER_BKPT_DUMP_OFF"), nullptr, 0) : 0;
        const uint32_t dbase = c.reg(dreg) + doff;
        if (getenv("IOSUSER_BKPT_DUMP") && mem().is_mapped(dbase) && mem().is_mapped(dbase + 95)) {
            fprintf(stderr, "[bkpt]   [r%d+0x%x]:", dreg, doff);
            for (int i = 0; i < 24; i++) { uint32_t v; v = mem().r32(dbase + 4 * i); fprintf(stderr, " %08x", v); }
            fprintf(stderr, "\n");
            // IOSUSER_BKPT_DUMP_DEREF=<off>: also 96 bytes at [dbase] + off (follow one pointer).
            if (const char* dd = getenv("IOSUSER_BKPT_DUMP_DEREF")) {
                uint32_t p = mem().r32(dbase) + (uint32_t)strtoul(dd, nullptr, 0);
                if (mem().is_mapped(p) && mem().is_mapped(p + 95)) {
                    fprintf(stderr, "[bkpt]   [[r%d+0x%x]+%s]:", dreg, doff, dd);
                    for (int i = 0; i < 24; i++) fprintf(stderr, " %08x", mem().r32(p + 4 * (uint32_t)i));
                    fprintf(stderr, "\n");
                }
            }
        }
        invalidate(t, at, 4);
        c.set_reg(15, at);
        return;
    }
    if (imm == kSvcSwap) {  // swp r2, r1, [r0]
        uint32_t a = c.reg(0);
        if ((a & 3) || !mem().is_mapped(a)) { c.on_fault(c.reg(15), "swp"); return; }
        c.set_reg(2, mem().xchg32(a, c.reg(1)));
        return;
    }
    if (imm == kSvcFence) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        uint32_t lr = c.reg(14);
        c.set_cpsr((c.cpsr() & ~0x20u) | ((lr & 1) ? 0x20u : 0));
        c.set_reg(15, lr & ~1u);
        return;
    }
    if (imm == kSvcYuvShadow) { gfx::y420_shadow(c.reg(0)); return; }
    if (imm == kSvcUnlock) {  // str r1, [r0] with release semantics (_spin_unlock)
        uint32_t a = c.reg(0);
        if ((a & 3) || !mem().is_mapped(a)) { c.on_fault(c.reg(15), "spin unlock"); return; }
        mem().store32_sc(a, c.reg(1));
        return;
    }
    if (imm != 0x80) {
        fprintf(stderr, "[kern] svc #0x%x (not 0x80) at pc=0x%08x\n", imm, c.reg(15));
        stop(128 + 5);
        return;
    }
    if (task().bkpt_deferred) arm_breakpoints(task());
    int32_t r12 = (int32_t)c.reg(12);
    if (r12 == (int32_t)0x80000000) { platform(c.reg(3)); return; }
    // IOSUSER_STATS: time every syscall/trap (kern/stats.h). The key is taken before dispatch
    // (registers change); the destructor records it on every return path.
    struct StatTimer {
        int key = 0; uint64_t t0 = 0;
        ~StatTimer() { if (t0) stats::sys_done(key, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0); }
    } stat_timer;
    // perf: this call's host-handler / blocked time on this thread (host/perf.h; one branch when off).
    // mach_msg's key is replaced by the MIG routine or IOKit selector when it goes to a kernel port.
    perf::CallScope perf_call(r12 < 0 ? perf::kKeyTrap | (uint32_t)-r12 : perf::kKeyBsd | ((r12 ? (uint32_t)r12 : c.reg(0)) & 0xffffffu));
    if (stats::on) {
        stats::svc80.fetch_add(1, std::memory_order_relaxed);
        int key = r12 ? r12 : (int32_t)c.reg(0);
        if ((key == -31 || key == -32) && (c.reg(1) & 2)) key = -310;   // mach_msg_trap with MACH_RCV_MSG
        stat_timer.key = key;
        stat_timer.t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    }
    Thread& cur = thread();
#ifndef IOS_USER_COOPERATIVE
    // R5b: one relaxed load; the thread applies its task's host QoS class here (kern/qos.h).
    if (__builtin_expect(cur.qos_epoch != qos::g_epoch.load(std::memory_order_relaxed), 0)) qos::check(cur);
#endif
#ifdef IOS_USER_COOPERATIVE
    coop_before_svc(cur);   // entry registers for a restart, hostio syscall context (SCHED-SEAMS.md)
    struct AfterSvc { Kernel& k; Thread& t; ~AfterSvc() { k.coop_after_svc(t); } } after_svc{*this, cur};
#endif
    for (int i = 0; i < 7; i++) cur.sys_r[i] = c.reg(i);
    cur.sys_r[7] = c.reg(8);
    cur.sys_pc = c.reg(15); cur.sys_lr = c.reg(14); cur.sys_r7 = c.reg(7);
    if (c.is64()) { cur.sys_fp64 = c.xreg(29); cur.sys_lr64 = c.xreg(30); }
    cur.in_sys = r12 ? r12 : 0x10000 + (int32_t)c.reg(0);
    if (__builtin_expect(syscall_lr_on(), 0) && r12 > 0 && !c.is64()) syscall_lr_note(*this, c, r12);
    // in_sys = 0 BEFORE reading fork_gate (both seq_cst): fork_quiesce bumps fork_gate, then reads in_sys.
    // Either it sees 0 (and waits for this thread to gate at the block end), or this thread sees the gate.
    struct Clear { Kernel& k; Thread& t; ~Clear() { t.in_sys.store(0); if (t.task->fork_gate.load()) k.fork_gate_wait(t); } } clear{*this, cur};
    if (r12 < 0) {
        if (c.is64() && r12 == -3) { c.set_xreg(0, mach_absolute_time()); return; }   // one 64-bit register, not r0:r1
        mach_trap(r12);
#ifdef IOS_USER_COOPERATIVE
        if (ipc.cv.parked()) return;   // restarting: no signals on a rewound svc
#endif
        if (task().exiting) { c.halt(); return; }   // as Kernel::bsd: an exiting task's thread does not run on
        suspend_point(*current());
        if (!task().exiting && (current()->kicked || task().sigpending)) deliver_signals(thread());
        return;
    }
    uint32_t a[8];
    if (c.is64()) {   // x16 = number (0: indirect, number in x0), args x0..x7 (kern/abi64.h)
        uint64_t x[9] = {};
        for (int i = 0; i < 8; i++) x[i] = c.xreg(i);
        int num = r12;
        const uint64_t* args = x;
        if (r12 == 0) { num = (int)x[0]; args = x + 1; }
        abi64::bsd_args(num, args, a);
        bsd(num, a);
        return;
    }
    if (r12 == 0) {  // indirect: number in r0, args shifted by one register
        uint32_t num = c.reg(0);
        a[0] = c.reg(1); a[1] = c.reg(2); a[2] = c.reg(3); a[3] = c.reg(4);
        a[4] = c.reg(5); a[5] = c.reg(6); a[6] = c.reg(8); a[7] = 0;
        bsd((int)num, a);
        return;
    }
    a[0] = c.reg(0); a[1] = c.reg(1); a[2] = c.reg(2); a[3] = c.reg(3);
    a[4] = c.reg(4); a[5] = c.reg(5); a[6] = c.reg(6); a[7] = c.reg(8);
    bsd(r12, a);
}

static const char* name_of(const std::map<int, const char*>& m, int n);

void Kernel::print_frames(Task& t, uint32_t fp) {
    fprintf(stderr, "[frames]");
    for (int i = 0; i < 24 && fp && !(fp & 3) && t.mem && t.mem->is_mapped(fp); i++) {
        uint32_t next = t.mem->r32(fp), lr = t.mem->r32(fp + 4);
        uint32_t base = 0;
        if (lr < 0x30000000u)   // outside the shared cache: find the image's mach header
            for (uint32_t a = lr & ~0xfffu, n = 0; a && n < 1024; a -= 0x1000, n++)
                if (t.mem->is_mapped(a) && t.mem->r32(a) == 0xfeedfaceu) { base = a; break; }
        // Image name: last path component of LC_ID_DYLIB (dylibs outside the cache, e.g. iOS 3.0 has none).
        std::string nm;
        if (base) {
            uint32_t ncmds = t.mem->r32(base + 16), p = base + 28;
            for (uint32_t k = 0; k < ncmds && k < 128 && t.mem->is_mapped(p); k++) {
                uint32_t cmd = t.mem->r32(p), sz = t.mem->r32(p + 4);
                if (cmd == 0xd && sz > 24 && sz < 1024) {
                    for (uint32_t q = p + t.mem->r32(p + 8); q < p + sz; q++) {
                        char ch = 0; t.mem->read(q, &ch, 1);
                        if (!ch) break;
                        nm = ch == '/' ? std::string() : nm + ch;
                    }
                    break;
                }
                if (!sz) break;
                p += sz;
            }
        }
        if (base) fprintf(stderr, " 0x%08x(img 0x%x%s%s+0x%x)", lr, base, nm.empty() ? "" : " ", nm.c_str(), lr - base);
        else fprintf(stderr, " 0x%08x", lr);
        if (next <= fp) break;
        fp = next;
    }
    fprintf(stderr, "\n");
}

// arm64: x29 frame chain {fp, lr}; addresses are 64-bit window addresses (low half = offset).
void Kernel::print_frames64(Task& t, uint64_t fp, uint64_t lr0) {
    fprintf(stderr, "[frames64] 0x%llx", (unsigned long long)lr0);
    for (int i = 0; i < 32 && fp && !(fp & 7) && t.mem && t.mem->is_mapped((uint32_t)fp); i++) {
        uint64_t next = t.mem->r64((uint32_t)fp), lr = t.mem->r64((uint32_t)fp + 8);
        fprintf(stderr, " 0x%llx", (unsigned long long)lr);
        if (next <= fp) break;
        fp = next;
    }
    fprintf(stderr, "\n");
}

void Kernel::dump_threads() {
    std::unique_lock<std::mutex> lk(ipc.mu, std::defer_lock);
    for (int i = 0; i < 50 && !lk.try_lock(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    for (auto& tp : tasks)
        if (!tp->zombie && tp->mem) { dump_task(*tp, lk.owns_lock()); kq_dump_stuck(*tp); }
}

// One task's threads: syscall + entry args, receive port for mach_msg waits (only with Ipc::mu held), r7 chain.
void Kernel::dump_task(Task& t, bool ipc_locked) {
    {
        fprintf(stderr, "[dump] pid %d %s (%zu threads)\n", t.pid, t.exe.c_str(), t.threads.size());
        if (const char* dm = getenv("IOSUSER_DUMP_MEM")) {   // "hexaddr:len,..." words of guest memory
            std::string spec(dm);
            size_t pos = 0;
            while (pos < spec.size()) {
                size_t e = spec.find(',', pos);
                std::string one = spec.substr(pos, e == std::string::npos ? std::string::npos : e - pos);
                pos = e == std::string::npos ? spec.size() : e + 1;
                bool deref = !one.empty() && one[0] == '*';   // "*addr:len": dump at the pointer stored at addr
                uint32_t addr = (uint32_t)strtoul(one.c_str() + (deref ? 1 : 0), nullptr, 16);
                if (deref) addr = t.mem->r32(addr);
                size_t c = one.find(':');
                uint32_t len = c == std::string::npos ? 16 : (uint32_t)strtoul(one.c_str() + c + 1, nullptr, 0);
                fprintf(stderr, "[dump]   mem %08x:", addr);
                for (uint32_t o = 0; o < len; o += 4) fprintf(stderr, " %08x", t.mem->r32(addr + o));
                fprintf(stderr, "\n");
            }
        }
        for (Thread* th : t.threads) {
            int32_t n = th->in_sys.load();
            if (!n) {
                // Racy read of a running thread's registers (debug only): last JIT-exit pc/lr, r7 chain, last syscall site.
                uint32_t pc = th->cpu ? th->cpu->reg(15) : 0, lr = th->cpu ? th->cpu->reg(14) : 0, fp = th->cpu ? th->cpu->reg(7) : 0;
                fprintf(stderr, "[dump]   t%llu running pc~0x%08x lr~0x%08x last-sys pc=0x%08x lr=0x%08x bt:", (unsigned long long)th->tid, pc, lr,
                        th->sys_pc, th->sys_lr);
                for (int i = 0; i < 16 && fp; i++) {
                    uint32_t fr[2] = {};
                    if (!t.mem->read(fp, fr, 8)) break;
                    fprintf(stderr, " %08x", fr[1]);
                    if (fr[0] <= fp) break;
                    fp = fr[0];
                }
                fprintf(stderr, "\n");
                continue;
            }
            const char* nm = n == kInSysGles ? "gles" : n < 0 ? "mach" : name_of(table.bsd_names, n >= 0x10000 ? n - 0x10000 : n);
            fprintf(stderr, "[dump]   t%llu(kp=0x%x kq=%d) %s %d(0x%x, 0x%x, 0x%x, 0x%x, 0x%x, 0x%x) pc=0x%08x lr=0x%08x", (unsigned long long)th->tid,
                    th->wq_kport, th->wq_cur_kqfd, nm, n,
                    th->sys_r[0], th->sys_r[1], th->sys_r[2], th->sys_r[3], th->sys_r[4], th->sys_r[5], th->sys_pc, th->sys_lr);
            if (n == -31 && (th->sys_r[1] & 2) && ipc_locked) {
                uint32_t rn = th->sys_r[4];
                ipc::Entry* e = t.space.find(rn);
                if (e && e->port) fprintf(stderr, " rcv %s#%llu q=%zu%s%s%s", e->port->label.c_str(), (unsigned long long)e->port->serial, e->port->queue.size(),
                                          timers ? timers->describe(e->port.get()).c_str() : "",
                                          e->port->reply_target.empty() ? "" : " -> ", e->port->reply_target.c_str());
                else if (e && e->pset) {
                    // S1: every member (label#serial, queued messages, mk_timer state), to see who should wake it.
                    fprintf(stderr, " rcv pset(%zu):", e->pset->members.size());
                    for (ipc::Port* p : e->pset->members)
                        fprintf(stderr, " %s#%llu q=%zu%s", p->label.c_str(), (unsigned long long)p->serial, p->queue.size(),
                                timers ? timers->describe(p).c_str() : "");
                }
                if (th->sys_r[1] & 1) fprintf(stderr, " send id %d", (int32_t)t.mem->r32(th->sys_r[0] + 20));
            }
            if (n == 515 && th->sys_r[2] == 0xffffffff && th->sys_r[4] && t.mem->is64) {
                uint32_t q = th->sys_r[4];
                uint64_t tgt = 0, st = 0, lbl = 0;
                t.mem->read(q + 0x28, &tgt, 8);
                t.mem->read(q + 0x38, &st, 8);
                t.mem->read(q + 0x48, &lbl, 8);
                char lb[64] = {};
                if ((lbl >> 32) == 1) t.mem->read((uint32_t)lbl, lb, 63);
                fprintf(stderr, " [dq=0x%x st=0x%llx tgt=0x%llx lbl=\"%s\"]", q, (unsigned long long)st, (unsigned long long)tgt, lb);
            }
            fprintf(stderr, "\n");
            if (th->sys_fp64) print_frames64(t, th->sys_fp64, th->sys_lr64);
            else print_frames(t, th->sys_r7);
        }
    }
}

static const char* name_of(const std::map<int, const char*>& m, int n) {
    auto it = m.find(n);
    return it == m.end() ? "?" : it->second;
}

void Kernel::bsd(int num, const uint32_t* a) {
    Vfs::set_thread_root(task().chroot_root);   // guest absolute paths resolve under the caller's chroot
    auto it = table.bsd.find(num);
    Ret r;
    cpu::Cpu& c = cpu();
    if (it == table.bsd.end()) {
        fprintf(stderr, "[bsd] [%d] UNIMPLEMENTED %d %s(0x%x, 0x%x, 0x%x, 0x%x, 0x%x) lr=0x%08x -> ENOSYS\n", task().pid, num,
                name_of(table.bsd_names, num), a[0], a[1], a[2], a[3], a[4], c.reg(14));
        r = Ret::fail(ENOSYS);
    } else {
        r = it->second(*this, a);
        if (trace)
            fprintf(stderr, "[bsd] %d/t%llu %s(0x%x, 0x%x, 0x%x, 0x%x) = %lld%s%s\n", task().pid, (unsigned long long)thread().tid,
                    name_of(table.bsd_names, num), a[0], a[1], a[2], a[3], (long long)r.val, r.err ? " errno=" : "",
                    r.err ? strerror(r.err) : "");
    }
    // Exiting task: no result is written back, so the thread must not run on (XNU: it never returns to user space).
    // exit_task halts every thread, but a syscall that ends between its exiting flag and this thread's halt used to
    // return into guest code with stale x0 / carry (e.g. thread_selfid -> cerror with no TSD -> SIGSEGV).
    if (task().exiting) { c.halt(); return; }
#ifdef IOS_USER_COOPERATIVE
    if (r.err == iosweb::hostio_web::kParkErrno && !current()->kicked) {   // hostio would block: park on its key
        auto p = iosweb::hostio_web::take_park();
        ipc.cv.park_hostio(p.key, p.deadline_ns < 0 ? ~0ull : (uint64_t)p.deadline_ns, std::move(p.hold));
    }
    if (r.err == iosweb::hostio_web::kParkErrno) r.err = EINTR;
    if (ipc.cv.parked()) return;
    if (r.err) r.err = coop::darwin_errno(r.err);   // host (musl) errno -> guest (Darwin)
#endif
    if (!r.keep) {
        if (r.err) {
            c.set_reg(0, (uint32_t)r.err);
            c.set_carry(true);
        } else {
            if (c.is64()) {
                // One 64-bit register: wide results whole, addresses back into the window, the rest zero-extended
                // (the high half of a 32-bit value is not looked at by the libsystem stubs, but keep it clean).
                uint64_t v = r.wide ? (uint64_t)r.val : (uint64_t)(uint32_t)r.val;
                if (!r.wide && abi64::bsd_returns_addr(num) && (uint32_t)r.val) v = abi64::va((uint32_t)r.val);
                if (r.wide && abi64::bsd_returns_pair(num)) {   // r0:r1 pair (fork, pipe, gettimeofday): x0, x1
                    c.set_xreg(0, (uint32_t)v);
                    c.set_xreg(1, (uint32_t)(v >> 32));
                } else {
                    c.set_xreg(0, v);
                }
            } else {
                c.set_reg(0, (uint32_t)r.val);
                if (r.wide) c.set_reg(1, (uint32_t)((uint64_t)r.val >> 32));
            }
            c.set_carry(false);
        }
    }
    suspend_point(*current());
    if (current()->kicked || task().sigpending) deliver_signals(thread());
}

void Kernel::platform(uint32_t r3) {
    cpu::Cpu& c = cpu();
    switch (r3) {
    case 0:  // icache invalidate (addr r0, len r1)
    case 1:  // dcache flush
        invalidate(task(), c.reg(0), c.reg(1), Inval::CacheFlush);
        break;
    case 2:  // thread_set_cthread_self
        c.set_tls(c.reg(0));
        if (trace) fprintf(stderr, "[plat] t%llu set_cthread_self 0x%08x\n", (unsigned long long)thread().tid, c.reg(0));
        break;
    case 3:  // get cthread self
        c.set_reg(0, c.tls());
        break;
    default:
        fprintf(stderr, "[plat] UNIMPLEMENTED platform call r3=%u\n", r3);
    }
}

uint32_t Kernel::do_mmap(Task& t, uint32_t addr, uint32_t len, uint32_t prot, uint32_t flags, int gfd, int64_t off, int& err) {
    // gfd is a guest fd of t (-1 for anonymous).
    const uint32_t MAP_SHARED_ = 1, MAP_FIXED_ = 0x10, MAP_ANON_ = 0x1000;
    err = 0;
    if (len == 0) { err = EINVAL; return 0; }
    mem::GuestMem& m = *t.mem;
    bool anon = (flags & MAP_ANON_) || gfd < 0;
    int fd = anon ? -1 : t.fds.host(gfd);
    if (!anon && fd < 0) { err = EBADF; return 0; }
    // A 64-bit task's pages are 16K (vm_page_size): lengths round to 16K too (zero past EOF), as libmalloc and
    // dyld expect. 32-bit: 4K.
    const uint32_t pmask = m.is64 ? 0x3fffu : mem::kPageMask;
    uint32_t alen = (uint32_t)(((uint64_t)len + pmask) & ~(uint64_t)pmask);
    uint32_t where;
    bool shared = (flags & MAP_SHARED_) != 0;
    if (alen >= (64u << 20))
        fprintf(stderr, "[mm] pid %d %s: large mmap %u MB prot %u flags 0x%x fd %d off 0x%llx\n", t.pid, t.exe.c_str(), alen >> 20, prot, flags, gfd,
                (unsigned long long)off);
    {
        std::lock_guard<std::recursive_mutex> g(m.mu);
        if (flags & MAP_FIXED_) {
            where = addr & ~mem::kPageMask;
            // A 64-bit fixed map at a 4K (not 16K) address (dyld does these): the 16K-rounded length must not
            // run into pages already mapped past the 4K-rounded request, or the remap zeroes them
            // (LaunchServices' guard page mmap(store_end, 0x1000, PROT_NONE, MAP_FIXED) wiped the first page
            // of the next store copy received by IPC, and every UTType lookup then crashed).
            const uint32_t alen4 = (uint32_t)(((uint64_t)len + mem::kPageMask) & ~(uint64_t)mem::kPageMask);
            if (m.is64 && alen > alen4 && !m.range_free(where + alen4, alen - alen4)) alen = alen4;
        } else if (shared) {
            where = m.find_free_aligned(alen, t.mmap_hint);
            if (!where) { err = ENOMEM; return 0; }
        } else {
            where = (addr && m.range_free(addr & ~mem::kPageMask, alen)) ? (addr & ~mem::kPageMask) : m.find_free(alen, t.mmap_hint);
            if (!where) { err = ENOMEM; return 0; }
        }
        // MAP_SHARED: really shared host pages (across fork, and between tasks mapping the same file).
        bool done = false;
        if (shared) done = anon ? m.map_shared_anon(where, alen, (uint8_t)(prot & 7)) : m.map_shared_file(where, alen, (uint8_t)(prot & 7), fd, off);
        if (shared && !done && (trace || alen >= (1u << 20))) fprintf(stderr, "[mm] pid %d %s: MAP_SHARED %u KB fd %d off 0x%llx at 0x%x: no host-shared mapping, private copy\n", t.pid, t.exe.c_str(), alen >> 10, gfd, (unsigned long long)off, where);
        if (done && stats::on && !anon) stats::fd_read(fd, off, alen, true);   // length only (upper bound)
        if (done) { invalidate(t, where, alen, Inval::Mmap); return where; }
        m.map(where, alen, (uint8_t)(prot & 7));
    }
    invalidate(t, where, alen, Inval::Mmap);
    if (!anon) {
        // In 1 MB pieces: a GuestSpan of the whole length is a host buffer as big as the map (a failed big
        // MAP_SHARED would throw bad_alloc here).
        ssize_t total = 0;
        for (uint32_t done_n = 0; done_n < len;) {
            uint32_t c = std::min<uint32_t>(len - done_n, 1u << 20);
            mem::GuestSpan buf(m, where + done_n, c, false, true);
            ssize_t n = hostio::pread(fd, buf.data(), c, off + done_n);
            buf.done(n);
            if (n < 0) { err = errno; m.unmap(where, alen); return 0; }
            total += n; done_n += c;
            if ((uint32_t)n < c) break;   // EOF: the rest stays zero
        }
        if (stats::on) stats::fd_read(fd, off, total);
    }
    return where;
}

}  // namespace kern
