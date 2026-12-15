// ios-user: usermode emulator for real iOS userland (no XNU). Loads the guest Mach-O and the
// real /usr/lib/dyld from a mounted rootfs, maps the dyld shared cache, and JIT-runs 32-bit
// ARM code through dynarmic; every svc is served by kern/.
//
//   ios-user --root <dir> [--overlay <dir>] [--devicetree <DeviceTree.bin>] [--trace]
//            [--headless] [--png-dir <dir>] [--png-every <s>] [--script <file>] [--seconds <s>]
//            [--gl on|off] [--net on|off] [--on-reboot restart|exit|warm]
//            [--api [host:]port] [--api-parent <pid>] <guest path> [args...]
//
// The guest runs on worker host threads; the host main thread runs the AppKit display loop
// (host::Display), or, with --headless, only waits for the guest.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <functional>
#include <TargetConditionals.h>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <climits>
#include <csignal>
#include <algorithm>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include "cpu/dynarmic_a32.h"
#include "gfx/gfx.h"
#include "metal/metal_host.h"
#include "bio/mesa.h"
#include "hid/hid.h"
#include "host/display.h"
#include "host/api.h"
#include "host/spinner.h"
#include "audio/audio.h"
#include "audio/amc.h"
#include "net/net.h"
#include "net/wifi.h"
#include "kern/iokit/registry.h"
#include "kern/iokit/user_client.h"
#include "kern/kernel.h"
#include "cpu/jit_pcache.h"
#include "kern/seed.h"
#include "kern/vfs.h"
#include "loader/macho.h"
#include "profile/profile.h"
#include "mem/guest_mem.h"
#include "kern/stats.h"
#include "host/perf.h"
#include <mach/mach.h>
#include <malloc/malloc.h>
#ifndef IOSUSER_SOFTMEM
#include <mach/mach_vm.h>
#endif
#include <time.h>
#include <unordered_map>
#ifdef IOS_USER_GLES
#include "gles/gles_host.h"
#include "kern/timerq.h"
#endif

static void usage() {
    fprintf(stderr,
            "usage: ios-user --root <dir> [--overlay <dir>] [--devicetree <file>] [--trace] [--env K=V]...\n"
            "                [--headless] [--png-dir <dir>] [--png-every <seconds>] [--script <file>]\n"
            "                [--seconds <n>] [--gl on|off] [--net on|off] [--on-reboot restart|exit|warm]\n"
            "                [--profile <os>[:<device>]] [--list-profiles]\n"
            "                [--api [host:]port] [--api-parent <pid>] <guest path> [args...]\n"
            "  --api: embedding WebSocket server on loopback (host/api.h; token from PURPLISH_API_TOKEN)\n");
    exit(2);
}

extern "C" int _NSGetExecutablePath(char* buf, uint32_t* bufsize);   // <mach-o/dyld.h> clashes with kern/ipc names
// --on-reboot warm: the host app's say after the guest's tasks have ended (all of iOS is down). 1 = boot iOS again,
// 0 = end the run. Called on a host thread; may block (e.g. until the user starts iOS again). This weak default (Mac:
// no host app) returns -1: RB_AUTOBOOT boots again, RB_HALT ends the run. apprt/ios/main.mm defines the real one.
// IOSUSER_BOOT_AFTER_HALT=1 (test): boot again after a power off too, as the app does once the device is picked.
// Fatal end of the run (guest launchd died, restart failed, JIT code pool exhausted). The host app defines it
// (apprt/ios/main.mm): shows the reason in its UI and never returns, so the user can share the log instead of the
// app just vanishing. ios_user_fatal_ui() says whether the host defines it. These weak defaults (CLI, tests, Mac
// app): nothing; the run _exits with the code as before.
extern "C" __attribute__((weak)) bool ios_user_fatal_ui(void) { return false; }
extern "C" __attribute__((weak)) void ios_user_fatal_hook(int code, const char* why) { (void)code; (void)why; }

extern "C" __attribute__((weak)) int ios_user_reboot_hook(int howto) {
    (void)howto;
    // IOSUSER_TEST_ERASE_BASE=<dir> (test): replace the overlay (the host cwd) with a copy of <dir>, as the app's Erase does.
#if !TARGET_OS_IPHONE
    if (const char* b = getenv("IOSUSER_TEST_ERASE_BASE"); b && *b) {
        char ov[PATH_MAX];
        if (getcwd(ov, sizeof ov)) {
            std::string cmd = std::string("rm -rf '") + ov + "' && cp -Rp '" + b + "' '" + ov + "'";
            fprintf(stderr, "ios-user: test erase: %s (%d)\n", ov, system(cmd.c_str()));
        }
    }
#endif
    const char* e = getenv("IOSUSER_BOOT_AFTER_HALT");
    return e && atoi(e) ? 1 : -1;
}

// ios_user_request_reboot: the host app restarts iOS (as launchd's reboot() would, minus the shutdown). False when
// this run cannot (no --on-reboot warm, or not booted yet).
// Accelerometer + gyro HID services: iOS 4 and later (iOS 6 first; the iPhone 4 has both since 4.0).
static bool motion_sensors() { return atoi(profile::os().version) >= 4; }

static std::function<void(int)> g_host_reboot;
extern "C" bool ios_user_request_reboot(int howto) {
    if (!g_host_reboot) return false;
    g_host_reboot(howto);
    return true;
}

// ios_user_request_shutdown: the host app asks iOS to shut down properly, without SpringBoard's slider. launchd
// (pid 1) gets SIGTERM, as on a Mac: it sends every job SIGTERM, waits for them, then calls reboot(RB_AUTOBOOT)
// (its reboot_flags stay 0 without reboot2()). That one reboot() is turned into RB_HALT. If iOS is not down after
// kShutdownGraceS, the host powers it off itself: daemons are gone within a second, but a job that is dirty (open
// transaction, e.g. AppleIDAuthAgent just after boot) only gets SIGTERM from proc_terminate and may hold launchd
// for its whole transaction (16.8 s on the phone). False when this run cannot (not booted yet, launchd gone).
static std::atomic<bool> g_halt_next{false};
static std::atomic<unsigned> g_reboots{0};   // on_reboot calls: the fallback timer checks none came meanwhile
static std::function<bool()> g_host_shutdown;
static constexpr int kShutdownGraceS = 5;
extern "C" bool ios_user_request_shutdown(void) { return g_host_shutdown && g_host_shutdown(); }

// ios_user_memory_pressure: the host app was backgrounded or got a memory warning. Kills the apps the guest
// has suspended (as jetsam would) and posts EVFILT_VM pressure to the rest. -1 before the kernel is up.
static std::function<int(const char*)> g_host_pressure;
extern "C" void purplish_jit_pool_trim(void);   // cpu/dual_map.cpp (no-op without the pool)
extern "C" void purplish_jit_pool_probe(const char* docs);   // cpu/dual_map.cpp
extern "C" bool purplish_jit_pool_verify(bool reprepare);   // cpu/dual_map.cpp
extern "C" bool purplish_jit_pool_setup_late(void);   // cpu/dual_map.cpp
extern "C" const char* purplish_jit_mode(void);   // cpu/dual_map.cpp
extern "C" void purplish_jit_governor_hooks(int (*pressure)(const char*), bool (*kill)(bool));   // cpu/dual_map.cpp
extern "C" int ios_user_memory_pressure(const char* why) {
#ifdef OAKNUT_DUAL_MAP
    purplish_jit_pool_trim();
#endif
    return g_host_pressure ? g_host_pressure(why) : -1;
}
// ios_user_network_resume: the host app is in the foreground again (net::network_resume). No-op before the kernel is up.
static std::function<void()> g_net_resume;
extern "C" void ios_user_network_resume(void) { if (g_net_resume) g_net_resume(); }

// ios_user_pool_line: one line of soft-table frame pool use (MB) for the host app's footprint log.
extern "C" void ios_user_pool_line(char* buf, size_t n) {
    mem::PoolStats p;
    mem::pool_stats(p);
    const double mb = 4096.0 / (1 << 20);
    snprintf(buf, n, "pool: %.1f MB in use, %.1f MB free (%.1f MB stuck in part-used host pages), %.1f MB given back, %zu MB mapped",
             p.frames_in_use * mb, p.frames_free * mb, p.frames_free_stuck * mb,
             p.released_host_pages * (p.host_page / 4096) * mb, p.chunks);
}

static void poolstat_glue(const char* tag) {   // script poolstat / pressure: pool use + this process's footprint
    char b[256];
    ios_user_pool_line(b, sizeof b);
    task_vm_info_data_t vi{};
    mach_msg_type_number_t cnt = TASK_VM_INFO_COUNT;
    double fp = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &cnt) == KERN_SUCCESS ? vi.phys_footprint / 1048576.0 : -1;
    fprintf(stderr, "[glue] %s: phys_footprint %.1f MB, %s\n", tag, fp, b);
}

using Clock = std::chrono::steady_clock;
static Clock::time_point g_t0;
static double since_start() { return std::chrono::duration<double>(Clock::now() - g_t0).count(); }

static double cpu_seconds() {
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

#ifdef IOS_USER_GLES
// GL guest service: one renderer per process, called on the trapping guest thread.
static gles::Host* g_gles = nullptr;
static int gles_rw(void* o, uint32_t va, void* buf, size_t len, bool write) {
    auto* m = static_cast<mem::GuestMem*>(o);
    return (write ? m->write(va, buf, len) : m->read(va, buf, len)) ? 0 : -1;
}
#ifdef IOSUSER_SOFTMEM
static std::atomic<uint64_t> g_gles_xlate{0}, g_gles_xlate_cow{0};
#endif
static void* gles_translate(void* o, uint32_t va, bool write) {
    auto* m = static_cast<mem::GuestMem*>(o);
#ifdef IOSUSER_SOFTMEM
    // Always writable, whatever `write` says: the renderer keeps these pointers for a surface's
    // lifetime and writes rendered frames through them (gles-host.c gles_page_ram always asks
    // for read). A read pointer could be the global zero page (every demand-zero page of every
    // task), a COW frame shared with another task, or a PROT_READ file page: a frame written
    // there corrupts other memory or kills the host. page_ptr(va, true) breaks the sharing first,
    // so the pointer is this task's own frame (or a MAP_SHARED region, shared on purpose) and
    // stays put when the guest stores to the page later (its identity is what the renderer
    // checks before every re-read and writeback: gles_surface_mapped).
    (void)write;
    if (!m->is_mapped(va)) return nullptr;
    static const bool stats = getenv("IOSUSER_GLES_XLATE_STATS") != nullptr;
    uint64_t all = g_gles_xlate.fetch_add(1, std::memory_order_relaxed) + 1;
    bool nowrite = reinterpret_cast<uintptr_t>(m->page_table()[va >> 12]) & 1;   // zero / COW / file page
    uint64_t cow = nowrite ? g_gles_xlate_cow.fetch_add(1, std::memory_order_relaxed) + 1 : g_gles_xlate_cow.load();
    if (stats && ((nowrite && !(cow & (cow - 1))) || !(all & (all - 1))))
        fprintf(stderr, "[gles] translate: %llu pages translated, %llu were NOWRITE (made private)\n",
                (unsigned long long)all, (unsigned long long)cow);
    return m->page_ptr(va, true);   // valid to the end of the 4K page (callers translate per page)
#else
    (void)write;
    return m->is_mapped(va) ? m->host_pages(va) : nullptr;   // native-only zero-copy
#endif
}
// Trace aid (gles_entry.c, tex trace): where the guest thread making this GL call came from.
extern "C" void (*gles_trace_where)(FILE* f);
static void gles_where(FILE* f) {
    kern::Thread* th = kern::Kernel::current();
    if (!th || !th->task || !th->task->mem) return;
    mem::GuestMem& m = *th->task->mem;
    fprintf(f, " at pc %08x lr %08x", th->sys_pc, th->sys_lr);
    uint32_t fp = th->sys_r7;
    for (int i = 0; i < 12 && fp && !(fp & 3) && m.is_mapped(fp) && m.is_mapped(fp + 4); i++) {
        fprintf(f, " %08x", m.r32(fp + 4));
        uint32_t next = m.r32(fp);
        if (next <= fp) break;
        fp = next;
    }
}
// Experimental 120 Hz (set in main): App Store apps get 60 Hz. vsync_cap_hz says which; the
// vsync loops (gfx::set_vsync_cap) and gles_service's present pacing both use it.
static std::atomic<bool> g_vsync_caps{false};
static std::string g_vsync_match;   // PURPLISH_VSYNC_APP_MATCH (test switch), written before g_vsync_caps is set
static int vsync_cap_hz(const std::string& exe) {
    bool app = exe.find("/var/mobile/Applications/") != std::string::npos ||
               (!g_vsync_match.empty() && exe.find(g_vsync_match) != std::string::npos);
    return app ? 60 : 0;
}
// Present pacing: a capped task's GL presents (GLES_OP_PRESENT / _SURFACE) at most once per 1/60 s. Games that
// loop on their own thread or an NSTimer never arm vsync (Doodle Jump): at 120 Hz compositing they would present,
// and step, 120 times a second. Waits before the call, outside the app gate.
static void gles_pace(kern::Task* t, uint32_t rt, mem::GuestMem& m) {
    int hz = t->pace_hz.load(std::memory_order_relaxed);
    if (hz < 0) {
        hz = vsync_cap_hz(t->exe);
        t->pace_hz.store(hz, std::memory_order_relaxed);
        if (hz) fprintf(stderr, "[vsync] %d %s: GL presents paced to %d Hz\n", t->pid, t->exe.c_str(), hz);
    }
    if (!hz) return;
    uint32_t w[2];
    if (gles_rw(&m, rt, w, sizeof w, false) != 0 || w[0] != gles::kCallGles || (w[1] != 0x1000 && w[1] != 0x1001)) return;
    const uint64_t period = 1000000000ull / (uint64_t)hz;
    uint64_t now = kern::timerq::steady_ns(), due = t->pace_due_ns.load(std::memory_order_relaxed);
    if (due && now < due) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(due - now));
        now = due;
    }
    const uint64_t base = due && now - due < period ? due : now;   // on schedule: keep the grid; late: restart it
    t->pace_due_ns.store(base + period, std::memory_order_relaxed);
    gfx::note_paced_present();
}

static void gles_service(mem::GuestMem& m, uint32_t rt) {
    if (!gles_trace_where) gles_trace_where = gles_where;
    gles::GuestMemory gm;
    gm.opaque = &m;
    gm.rw = gles_rw;
    gm.translate = gles_translate;
    // Debug: dump_task shows a thread here (or blocked on the app-inactive gate) as "gles" + its r7 chain.
    kern::Thread* th = kern::Kernel::current();
    if (th && th->task && !th->task->gl_used.load(std::memory_order_relaxed)) th->task->gl_used.store(true, std::memory_order_relaxed);
    if (th && th->task && g_vsync_caps.load(std::memory_order_relaxed)) gles_pace(th->task, rt, m);
    bool mark = th && th->cpu && th->in_sys.load() == 0;
    if (mark) {
        th->sys_pc = th->cpu->reg(15); th->sys_lr = th->cpu->reg(14); th->sys_r7 = th->cpu->reg(7);
        th->in_sys = kern::kInSysGles;
    }
    g_gles->handle_call(gm, rt);
    if (mark) th->in_sys = 0;
}
#endif

// --script: one command per line, "<seconds since start> <command> [args]":
//   T tap X Y | T swipe X0 Y0 X1 Y1 [ms] | T button home|power|volup|voldown [ms] | T png NAME | T quit
//   | T restart (test: act as if launchd called reboot(RB_AUTOBOOT))
//   | T finger on|off|known|unknown (Touch ID: a finger on/off the Home button's sensor; which finger)
//   (button: held for ms, default 100; e.g. "button power 3000" brings up "slide to power off")
struct ScriptCmd { double t; std::vector<std::string> w; };
static std::vector<ScriptCmd> load_script(const std::string& path) {
    std::vector<ScriptCmd> v;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        ScriptCmd c;
        if (!(ss >> c.t)) continue;
        std::string w;
        while (ss >> w) c.w.push_back(w);
        if (!c.w.empty()) v.push_back(c);
    }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.t < b.t; });
    return v;
}


// --- IOSUSER_STATS helpers (kern/stats.h) ---
// Host process memory: phys_footprint and resident size (TASK_VM_INFO), in bytes.
static void host_mem(uint64_t& footprint, uint64_t& resident) {
    task_vm_info_data_t vi{};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    footprint = resident = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &n) == KERN_SUCCESS) { footprint = vi.phys_footprint; resident = vi.resident_size; }
}
static uint64_t mapped_guest_pages(const mem::GuestMem& m) {
    const auto& p = m.prot_table();
    uint64_t n = 0;
    for (uint8_t b : p) n += (b & mem::Mapped) != 0;
    return n;
}
#ifdef IOSUSER_SOFTMEM
// Soft-table memory: no host page per guest page to query, so report guest mapped pages per live task
// plus the global frame pool (the real private memory) and the host footprint.
static void stats_memscan(kern::Kernel& k, const char* name) {
    uint64_t all = 0;
    size_t ntasks = 0;
    std::vector<const mem::GuestMem*> seen;
    for (auto& tp : k.tasks) {
        if (tp->zombie || !tp->mem) continue;
        if (std::find(seen.begin(), seen.end(), tp->mem) != seen.end()) continue;
        seen.push_back(tp->mem);
        ntasks++;
        for (uint8_t b : tp->mem->prot_table()) all += (b & mem::Mapped) != 0;
    }
    uint64_t fp, rs;
    host_mem(fp, rs);
    size_t fr = mem::GuestMem::frames_in_use();
    fprintf(stderr, "[stats] mem %s tasks=%zu guest_mapped_4k=%llu (%.1f MB) pool_frames=%zu (%.1f MB) | host phys_footprint=%.1f MB resident=%.1f MB\n",
            name, ntasks, (unsigned long long)all, all * 4096 / 1048576.0, fr, fr * 4096 / 1048576.0, fp / 1048576.0, rs / 1048576.0);
}
#else
// Physical page census over every live task plus the shared-cache template. Each host (16K) page
// with a mapped guest page is asked for its VM object + offset (mach_vm_page_info), so COW-shared
// pages (cache template -> tasks, fork parent -> child) and MAP_SHARED / IOSurface pages count once.
// Caller holds k.ipc.mu (tasks cannot go away); GuestMem tables are read without their lock.
static void stats_memscan(kern::Kernel& k, const char* name) {
    struct Key { uint64_t obj, off; bool operator==(const Key& o) const { return obj == o.obj && off == o.off; } };
    struct KH { size_t operator()(const Key& x) const { return std::hash<uint64_t>()(x.obj * 0x9E3779B97F4A7C15ull ^ x.off); } };
    struct Val { uint8_t mapped4k = 0, nonzero4k = 0; bool tmpl = false; };
    std::unordered_map<Key, Val, KH> pages;
    pages.reserve(1 << 20);
    const uint64_t hp = (uint64_t)getpagesize();
    const uint32_t per = (uint32_t)(hp / mem::kPageSize);
    struct Sum { uint64_t mapped4k = 0, hostpages = 0, present = 0, compressed = 0, absent = 0, cache_div4k = 0, cache_shared16k = 0; };
    auto scan = [&](const mem::GuestMem& m, bool tmpl, Sum& s) {
        const auto& prot = m.prot_table();
        for (uint64_t h = 0; h < (1ull << 32); h += hp) {
            uint8_t mapped = 0;
            for (uint32_t i = 0; i < per; i++) mapped += (prot[(h >> 12) + i] & mem::Mapped) != 0;
            if (!mapped) continue;
            s.mapped4k += mapped;
            s.hostpages++;
            vm_page_info_basic_data_t info{};
            mach_msg_type_number_t cnt = VM_PAGE_INFO_BASIC_COUNT;
            if (mach_vm_page_info(mach_task_self(), (mach_vm_address_t)m.host_pages((uint32_t)h), VM_PAGE_INFO_BASIC, (vm_page_info_t)&info, &cnt) != KERN_SUCCESS) { s.absent++; continue; }
            bool present = info.disposition & VM_PAGE_QUERY_PAGE_PRESENT, out = info.disposition & VM_PAGE_QUERY_PAGE_PAGED_OUT;
            if (!(present || out) || !info.object_id) { s.absent++; continue; }
            if (present) s.present++; else s.compressed++;
            Key key{info.object_id, (uint64_t)info.offset};
            auto it = pages.find(key);
            bool in_cache = h >= (k.cache_lo & ~(hp - 1)) && h < k.cache_hi;
            if (it == pages.end()) {
                Val v;
                v.tmpl = tmpl;
                v.mapped4k = mapped;
                if (present)
                    for (uint32_t i = 0; i < per; i++) {
                        const uint64_t* q = (const uint64_t*)m.host_pages((uint32_t)(h + i * mem::kPageSize));
                        bool nz = false;
                        for (uint32_t j = 0; j < mem::kPageSize / 8 && !nz; j++) nz = q[j] != 0;
                        v.nonzero4k += nz;
                    }
                else v.nonzero4k = mapped;
                pages.emplace(key, v);
                if (!tmpl && in_cache) s.cache_div4k += mapped;   // private copy of a cache page
            } else {
                if (mapped > it->second.mapped4k) it->second.mapped4k = mapped;
                if (!tmpl && in_cache && it->second.tmpl) s.cache_shared16k++;
            }
        }
    };
    Sum ts, all;
    if (k.cache_template) scan(*k.cache_template, true, ts);
    std::vector<const mem::GuestMem*> seen;
    size_t ntasks = 0;
    for (auto& tp : k.tasks) {
        if (tp->zombie || !tp->mem) continue;
        if (std::find(seen.begin(), seen.end(), tp->mem) != seen.end()) continue;
        seen.push_back(tp->mem);
        ntasks++;
        scan(*tp->mem, false, all);
    }
    uint64_t d16 = 0, d4 = 0, dnz = 0, d16_tmpl = 0, d4_tmpl = 0, dnz_tmpl = 0;
    for (auto& [key, v] : pages) {
        d16++; d4 += v.mapped4k; dnz += v.nonzero4k;
        if (v.tmpl) { d16_tmpl++; d4_tmpl += v.mapped4k; dnz_tmpl += v.nonzero4k; }
    }
    uint64_t fp, rs;
    host_mem(fp, rs);
    fprintf(stderr, "[stats] mem %s tasks=%zu guest_mapped_4k=%llu (%.1f MB) host_pages_mapped=%llu present_sum=%llu compressed_sum=%llu "
            "| template: mapped_4k=%llu present16k=%llu compressed16k=%llu | distinct_16k=%llu (%.1f MB) distinct_4k_mapped=%llu (%.1f MB) "
            "distinct_4k_nonzero=%llu (%.1f MB) | of which template: 16k=%llu 4k_mapped=%llu 4k_nonzero=%llu | cache pages private to a task 4k=%llu, task views of template 16k=%llu "
            "| host phys_footprint=%.1f MB resident=%.1f MB\n",
            name, ntasks, (unsigned long long)all.mapped4k, all.mapped4k * 4096 / 1048576.0, (unsigned long long)all.hostpages,
            (unsigned long long)all.present, (unsigned long long)all.compressed, (unsigned long long)ts.mapped4k, (unsigned long long)ts.present,
            (unsigned long long)ts.compressed, (unsigned long long)d16, d16 * hp / 1048576.0, (unsigned long long)d4, d4 * 4096 / 1048576.0,
            (unsigned long long)dnz, dnz * 4096 / 1048576.0, (unsigned long long)d16_tmpl, (unsigned long long)d4_tmpl, (unsigned long long)dnz_tmpl,
            (unsigned long long)all.cache_div4k, (unsigned long long)all.cache_shared16k, fp / 1048576.0, rs / 1048576.0);
}
#endif

#ifdef OAKNUT_DUAL_MAP
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size);   // cpu/dual_map.cpp
#endif

namespace media { void registerUserClients(std::shared_ptr<gfx::Gfx> g); void registerCamera(std::shared_ptr<gfx::Gfx>); }
#ifdef __APPLE__
extern "C" intptr_t _dyld_get_image_vmaddr_slide(uint32_t image_index);   // <mach-o/dyld.h> clashes (see above)
#endif
// Guest GL frames presented (gles/src/host.cpp; weak 0 in host/perf.cpp), for the [stats] line.
#ifndef IOS_USER_COOPERATIVE
extern "C" uint64_t gles_present_frames;
static uint64_t gl_frames() { return __atomic_load_n(&gles_present_frames, __ATOMIC_RELAXED); }
#else
static uint64_t gl_frames() { return 0; }
#endif

int main(int argc, char** argv) {
#ifdef __APPLE__
    // Host crash triage: dynarmic's "Unhandled EXC_BAD_ACCESS at pc X" names a host pc; X - slide = the
    // address for `atos -o ios-user` (S2: one unexplained host crash during boot).
    fprintf(stderr, "[host] ios-user slide=0x%lx\n", (long)_dyld_get_image_vmaddr_slide(0));
#endif
    std::string root, overlay, devicetree, png_dir, script_path, profile_spec;
    bool trace = false, headless = false;
    std::string api_spec;   // --api [host:]port (host/api.h)
    int api_parent = 0;     // --api-parent pid: quit when it exits
    double png_every = 1.0, seconds = 0;
    // --on-reboot: restart = re-exec the process (default), exit = end with code 3, warm = end every guest task and
    // boot a fresh launchd in this process (the host app: no exec on iOS, and the JIT pool must survive).
    enum class RebootMode { Restart, Exit, Warm } reboot_mode = RebootMode::Restart;
    char start_cwd[PATH_MAX] = {};
    // IOSUSER_DUMP_SYSCALLS=3|4|6: print the registered BSD syscall numbers of that iOS table, exit.
    if (const char* ds = getenv("IOSUSER_DUMP_SYSCALLS")) {
        if (*ds == '3') { for (auto& e : kern::ios3_table().bsd) printf("bsd %d\n", e.first); return 0; }
        const kern::SyscallTable& st = *ds == '4' ? kern::ios4_table() : kern::ios6_table();
        std::vector<int> nums;
        for (auto& e : st.bsd) nums.push_back(e.first);
        std::sort(nums.begin(), nums.end());
        for (int n : nums) printf("bsd %d\n", n);
        return 0;
    }
    getcwd(start_cwd, sizeof start_cwd);
#ifdef IOS_USER_GLES
    bool gl = true;
#else
    bool gl = false;
#endif
    std::vector<std::string> env = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/var/root", "USER=root", "SHELL=/bin/sh", "TERM=vt100"};
    const size_t n_default_env = env.size();
    int i = 1;
    for (; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--root" && i + 1 < argc) root = argv[++i];
        else if (a == "--overlay" && i + 1 < argc) overlay = argv[++i];
        else if (a == "--trace") trace = true;
        else if (a == "--devicetree" && i + 1 < argc) devicetree = argv[++i];
        else if (a == "--profile" && i + 1 < argc) profile_spec = argv[++i];
        else if (a == "--list-profiles") { profile::list(stdout); return 0; }
        else if (a == "--env" && i + 1 < argc) env.push_back(argv[++i]);
        else if (a == "--headless") headless = true;
        else if (a == "--api" && i + 1 < argc) api_spec = argv[++i];
        else if (a == "--api-parent" && i + 1 < argc) api_parent = atoi(argv[++i]);
        else if (a == "--png-dir" && i + 1 < argc) png_dir = argv[++i];
        else if (a == "--png-every" && i + 1 < argc) png_every = atof(argv[++i]);
        else if (a == "--script" && i + 1 < argc) script_path = argv[++i];
        else if (a == "--seconds" && i + 1 < argc) seconds = atof(argv[++i]);
        else if (a == "--gl" && i + 1 < argc) gl = std::string(argv[++i]) != "off";
        else if (a == "--net" && i + 1 < argc) net::config().enabled = std::string(argv[++i]) != "off";
        else if (a == "--on-reboot" && i + 1 < argc) {
            std::string v = argv[++i];
            reboot_mode = v == "exit" ? RebootMode::Exit : v == "warm" ? RebootMode::Warm : RebootMode::Restart;
        }
        else if (a.rfind("--", 0) == 0) usage();
        else break;
    }
    if (root.empty() || i >= argc) usage();
    if (getenv("IOSUSER_RESTARTED") && !script_path.empty()) {
        fprintf(stderr, "ios-user: restarted boot: --script %s not replayed\n", script_path.c_str());
        script_path.clear();
    }
    std::vector<std::string> gargv(argv + i, argv + argc);
    const std::string exe = gargv[0];
#ifndef IOS_USER_GLES
    if (gl) { fprintf(stderr, "ios-user: built without IOS_USER_GLES; --gl on ignored\n"); gl = false; }
#endif

    // Absolute paths: the host cwd moves to the overlay (AF_UNIX sun_path stays short).
    auto absolute = [](std::string& p) {
        if (p.empty()) return;
        char buf[PATH_MAX];
        if (realpath(p.c_str(), buf)) p = buf;
    };
    absolute(root);
    if (!overlay.empty()) { mkdir(overlay.c_str(), 0755); absolute(overlay); }
    if (!devicetree.empty()) absolute(devicetree);
    if (!png_dir.empty()) { mkdir(png_dir.c_str(), 0755); absolute(png_dir); }
    if (!script_path.empty()) absolute(script_path);
    // Version/device profile (profile/): auto from the rootfs and DeviceTree, or --profile.
    if (!profile::select(profile_spec, root, devicetree)) return 2;
    const profile::Device& pdev = profile::dev();
    if (!overlay.empty() && chdir(overlay.c_str()) < 0) perror("chdir overlay");
    signal(SIGPIPE, SIG_IGN);
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) { rl.rlim_cur = std::min<rlim_t>(rl.rlim_max, 49152); setrlimit(RLIMIT_NOFILE, &rl); }

    // Host-written overlay state. Runs again before a warm reboot boots (the host app may have erased the overlay).
    auto seed_overlay_dir = [&] {
    // GL on/off: dyld loads the overlay's OpenGLES (the qemu-ios gles-public build) instead of the
    // cached one only while this empty switch file exists (gles/README.md).
    if (!overlay.empty()) {
        std::string sw = overlay + "/System/Library/Caches/com.apple.dyld/enable-dylibs-to-override-cache";
        std::string bin = overlay + "/System/Library/Frameworks/OpenGLES.framework/OpenGLES";
        struct stat st;
        // iPhone OS 1.x has no shared cache: dyld takes the overlay's OpenGLES whatever the switch says, and
        // that build needs ObjC 2 classes 1.x CoreFoundation lacks (SpringBoard dies in dyld). Never GL there:
        // move an override (the app's IPSW package carries one) out of the way.
        if (profile::pre3()) {   // 2.x: also no shared cache, armv6
            if (gl) fprintf(stderr, "ios-user: iPhone OS %s runs without the GL override; GL off\n", profile::os().version);
            gl = false;
            if (stat(bin.c_str(), &st) == 0) rename(bin.c_str(), (bin + ".gl-off").c_str());
        }
        if (gl && stat(bin.c_str(), &st) != 0) {
            fprintf(stderr, "ios-user: --gl on but %s is missing; GL off\n", bin.c_str());
            gl = false;
        }
        if (gl) {
            // The overlay may not have the folder yet (a fresh install's overlay-base): without the switch dyld
            // keeps the cached OpenGLES and CoreAnimation draws in software.
            std::string d = overlay;
            for (const char* part : {"/System", "/Library", "/Caches", "/com.apple.dyld"}) { d += part; mkdir(d.c_str(), 0755); }
            int fd = open(sw.c_str(), O_CREAT | O_WRONLY, 0644);
            if (fd >= 0) close(fd);
            else fprintf(stderr, "ios-user: cannot create %s: %s (GL override not loaded)\n", sw.c_str(), strerror(errno));
        }
        else unlink(sw.c_str());
    }
    // Thermal policy. libSystem's OSThermalNotification levels are notifyd states: the current level
    // (com.apple.system.thermalstatus) and one threshold per mitigation. No userland binary in 8C148
    // sets the thresholds (on hardware the platform's thermal management publishes them), so every
    // state reads 0 and SpringBoard's "level >= appterminate threshold" test shows the thermal
    // lockout ("iPhone needs to cool down"). notifyd's own config sets them at start ("set" lines):
    // level 0 (normal) and thresholds 1..9 in kOSThermalMitigationNames order. Written when absent.
    kern::seed_overlay(root, overlay);   // fake disk nodes, time zone (kern/seed.cpp)
    if (!overlay.empty() && profile::os().seed_thermal) {
        std::string conf = overlay + "/private/etc/notify.conf";
        struct stat st;
        if (stat(conf.c_str(), &st) != 0) {
            mkdir((overlay + "/private").c_str(), 0755);
            mkdir((overlay + "/private/etc").c_str(), 0755);
            std::string text;
            if (FILE* f = fopen((root + "/private/etc/notify.conf").c_str(), "r")) {
                char buf[4096];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
                fclose(f);
            }
            if (!text.empty() && text.back() != '\n') text += '\n';
            text += "# ios-user: thermal levels (normal) and mitigation thresholds, as the thermal controller publishes them\n"
                    "set com.apple.system.thermalstatus 0\n";
            static const char* kMit[] = {"70percenttorch", "70percentbacklight", "50percenttorch", "50percentbacklight", "disabletorch",
                                         "25percentbacklight", "disablemapshalo", "appterminate", "devicerestart"};
            for (int i = 0; i < 9; i++) text += "set com.apple.system.thermalmitigation." + std::string(kMit[i]) + " " + std::to_string(i + 1) + "\n";
            if (FILE* f = fopen(conf.c_str(), "w")) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
        }
    }
    };
    seed_overlay_dir();
#ifdef IOS_USER_GLES
    if (gl) {
        gles::Host::Config gc;
        gc.trace = getenv("IOS_USER_GLES_TRACE") != nullptr;
        // Never destroyed: guest threads may trap until _exit. One per process (a second aborts): a host app that
        // switches devices runs this main again in the same process, so a later run reuses it, minus the old run's
        // contexts (every task of that run has ended).
        if (!g_gles) g_gles = new gles::Host(gc);
        else g_gles->reset();
        cpu::set_guest_service(&gles_service);
        // iOS 7 lazy flush (gles_host.h): backboardd flushes the display surface 5-7 times a frame; written
        // back once at the swap instead (gfx Config::sync_surface below). iOS 6 keeps the qualified path.
        // PURPLISH_GL_LAZY=0 turns it off (A/B).
        g_gles->set_lazy_flush(atoi(profile::os().version) >= 7 && strcmp(getenv("PURPLISH_GL_LAZY") ?: "1", "0") != 0);
        // iOS 7 framebuffer fetch (gles_host.h): CoreAnimation's backdrop blur needs it. iOS 6 keeps the
        // qualified capability answer. PURPLISH_GL_FETCH=0 turns it off (A/B).
        g_gles->set_framebuffer_fetch(atoi(profile::os().version) >= 7 && strcmp(getenv("PURPLISH_GL_FETCH") ?: "1", "0") != 0);
    }
#endif
    fprintf(stderr, "ios-user: display %s, GL %s\n", headless ? "headless" : "window", gl ? "on (gles host)" : "off (software CA)");

    // Display, input and the IOKit user clients behind them. A host app that switches devices calls this main again
    // in the same process: start from an empty service list (this run's device only).
    kern::iokit::clear_services();
    std::shared_ptr<hid::Hid> hidDev;
    {
        hid::Config hc;
        hc.trace = trace || getenv("IOSUSER_HID_TRACE");
        hc.width = (int)pdev.screen_w;
        hc.height = (int)pdev.screen_h;
        hc.touchPoints = profile::os().touch_points;
        hc.v6 = profile::os().hid_v6;
        hidDev = hid::Hid::create(hc);
        // Also publishes CMHIDTouchscreen / CMHIDButtons, and on iOS 4+ CMHIDAccelerometer / CMHIDGyro
        // (motion events use each version's IOHIDEvent layout; iOS 3 has no gyro and stays without).
        hid::registerUserClients(hidDev, motion_sensors(), atoi(profile::os().version) >= 6);
    }
    // Networking (net/): en0 Wi-Fi over host sockets; seeds the overlay's network preferences and
    // publishes the Wi-Fi IOKit entries (before load_device_tree). --net off: lo0 only.
    // Audio (audio/): iOS 6 IOAudio2Device probe. Opt-in while it is a probe (IOSUSER_AUDIO=1).
    if (profile::os().audio_v6) audio::register_ios6();
    // iPhone OS 2.x / 3.x: the hardware AAC decoder movie playback needs.
    if (profile::os().version[1] == '.' && (profile::os().version[0] == '2' || profile::os().version[0] == '3')) audio::register_amc();
    net::config().known_network = profile::os().wifi_known_network;
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') {
        net::config().sc_prefs_dir = "/private/var/root/Library/Preferences/SystemConfiguration";
        net::config().airport_join_mode = true;
        net::config().scan_ie_v1 = true;
        net::config().status_bitmask = true;
        kern::Vfs::start_bt_uart();
    }
    if (profile::os().version[0] == '2' && profile::os().version[1] == '.') {   // 2.x Aeropuerto autojoins only with JoinMode too
        net::config().apple80211_v2 = true;
        net::config().airport_join_mode = true;
    }
    net::setup(overlay, root, trace);
    host::DisplayCallbacks dcb;
    dcb.touch = [hidDev](host::TouchPhase p, int x, int y) {
        hidDev->touch(p == host::TouchPhase::Began ? hid::Phase::Began
                      : p == host::TouchPhase::Moved ? hid::Phase::Moved : hid::Phase::Ended, x, y);
    };
    dcb.touches = [hidDev](const std::vector<host::TouchPoint>& pts) {   // multitouch (window / iPhone app)
        std::vector<hid::Contact> cs;
        for (auto& p : pts)
            cs.push_back({p.id, p.phase == host::TouchPhase::Began ? hid::Phase::Began
                                : p.phase == host::TouchPhase::Moved ? hid::Phase::Moved : hid::Phase::Ended,
                          (float)p.x, (float)p.y});
        hidDev->touches(cs);
    };
    dcb.motion = [hidDev](const host::MotionSample& m) {   // iPhone app: CoreMotion, device frame
        if (m.hasAccel) hidDev->motion(hid::Sensor::Accel, m.ax, m.ay, m.az);
        if (m.hasGyro) hidDev->motion(hid::Sensor::Gyro, m.gx, m.gy, m.gz);
        if (m.hasMag) hidDev->motion(hid::Sensor::Compass, m.mx, m.my, m.mz);
    };
    dcb.battery = [](int pct, bool charging, bool external) {   // host apps: UIDevice / IOPowerSources battery
        kern::iokit::set_host_battery(pct, charging, external);
    };
    dcb.button = [hidDev](host::Button b, bool down) {
        static const hid::Button map[] = {hid::Button::Home, hid::Button::Power, hid::Button::VolumeUp, hid::Button::VolumeDown,
                                         hid::Button::Ringer, hid::Button::Home};
        if (b == host::Button::Home && profile::dev().touch_id) {
            bio::home_touch(down, [hidDev](bool d) { hidDev->button(hid::Button::Home, d); });
            return;
        }
        hidDev->button(map[(int)b], down);
    };
    // Experimental 120 Hz (Settings > Graphics, PURPLISH_VSYNC_HZ=30..240): iOS 6 only for now; tried there only.
    double vsync_hz = 60;
    if (const char* e = getenv("PURPLISH_VSYNC_HZ"); e && atoi(profile::os().version) == 6) {
        double hz = atof(e);
        if (hz >= 30 && hz <= 240) vsync_hz = hz;
    }
    dcb.vsyncHz = vsync_hz;
    std::unique_ptr<host::Display> display = host::Display::create((int)pdev.screen_w, (int)pdev.screen_h, "ios-user: " + exe, dcb, headless);
    if (!display) { fprintf(stderr, "ios-user: cannot create the display window\n"); return 1; }
    // --api: frames and input for an embedding app (Electron / three.js, apprt/electron). Hooks set below once
    // finish() exists; the server starts there.
    if (!api_spec.empty()) display = host::api::wrap(std::move(display), (int)pdev.screen_w, (int)pdev.screen_h);
    host::Display* disp = display.get();
    std::atomic<bool> first_frame{false};
    // Shutdown spinner (host/spinner.h): runs from the display server's clean exit (or reboot()) until the run ends
    // or the guest presents again (warm boot).
    std::atomic<bool> spinning{false};
    std::atomic<double> spin_t0{0};
    std::shared_ptr<gfx::Gfx> gfxDev;
    {
        gfx::Config gc;
        gc.vsyncHz = vsync_hz;
        gc.trace = trace || getenv("IOSUSER_GFX_TRACE");
        gc.v6 = profile::os().gfx_v6;
        gc.info_v5 = profile::os().surface_info_v5;
        gc.swap_v6 = profile::os().mfb_swap_v6;
        gc.v1 = profile::pre3();   // 2.0 CoreSurface keeps the 1.x selectors (sel 6 create, 4-byte id out)
#ifdef IOS_USER_GLES
        if (gl && atoi(profile::os().version) >= 7 && strcmp(getenv("PURPLISH_GL_LAZY") ?: "1", "0") != 0)
            gc.sync_surface = [](uint32_t address) {   // on the swapping guest thread: its task's GL contexts
                kern::Thread* th = kern::Kernel::current();
                if (!g_gles || !th || !th->task || !th->task->mem) return;
                gles::GuestMemory gm;
                gm.opaque = th->task->mem;
                gm.rw = gles_rw;
                gm.translate = gles_translate;
                g_gles->writeback(gm, address);
            };
#endif
        gc.width = pdev.screen_w;
        gc.height = pdev.screen_h;
        gc.present = [disp, &first_frame, &spinning](const uint32_t* px, uint32_t w, uint32_t) {
            spinning.store(false, std::memory_order_relaxed);
            disp->present(px, (int)w);
            if (!first_frame.exchange(true))
            {
                fprintf(stderr, "[glue] first frame presented at %.2f s (cpu %.1f s)\n", since_start(), cpu_seconds());
#ifdef OAKNUT_DUAL_MAP
                size_t live, hw, sz;
                if (getenv("IOSUSER_JIT_STATS") && purplish_jit_pool_usage(&live, &hw, &sz))
                    fprintf(stderr, "[jit] pool at first frame: live %.1f MB, high-water %.1f MB of %zu MB\n", live / 1048576.0, hw / 1048576.0, sz >> 20);
#endif
            }
        };
        gfxDev = std::make_shared<gfx::Gfx>(gc);
        gfx::registerUserClients(gfxDev);
        if (gl && atoi(profile::os().version) >= 13) {
            metal::init(gfxDev);
            cpu::set_metal_service(&metal::dispatch);
            kern::iokit::register_service(
                "AGXAccelerator", {"AGXAccelerator", "IOAcceleratorES", "IOAccelerator"},
                "<dict>"
                "<key>IOClass</key><string>AGXAccelerator</string>"
                "<key>MetalPluginName</key><string>GreenishMetal</string>"
                "<key>MetalPluginClassName</key><string>GreenishMTLDevice</string>"
                "<key>IOGLESBundleName</key><string>AppleMetalGLRenderer</string>"
                "<key>IOGLESMetalBundleName</key><string>AppleMetalGLRenderer</string>"
                "<key>IOGLESDefaultUseMetal</key><true/>"
                "</dict>");
        }
        if (atoi(profile::os().version) >= 13) {
            // libMobileGestalt's syscfg query (used by SpringBoardFoundation defaultWallpaperDictionary)
            // blocks on IOServiceAddMatchingNotification("IOServiceMatched", "AppleDiagnosticDataAccessReadOnly")
            // if this service is absent.
            kern::iokit::register_service(
                "AppleDiagnosticDataAccessReadOnly",
                {"AppleDiagnosticDataAccessReadOnly", "AppleDiagnosticDataAccess"},
                "<dict><key>IOClass</key><string>AppleDiagnosticDataAccessReadOnly</string></dict>");
        }
    }
    media::registerUserClients(gfxDev);
    media::registerCamera(gfxDev);
    // iPhone 5 on iOS 7: the launchd job for this board is the new CommCenter, whose AppleBasebandManager
    // (libBasebandManager TEMSModule::init) asserts fModemController when IOServiceGetMatchingService
    // finds no AppleBaseband; CommCenter then crash-loops and SpringBoard blocks in CoreTelephony's sync
    // XPC calls (boot 35 s slower, touch dead). An AppleBaseband entry with no working modem is enough:
    // ABM checks in, its user client calls fail, CommCenter stays up showing "Searching". The iPhone 4
    // runs CommCenterClassic (no ABM); iOS 6 left as it was.
    // AppleIPAppender (HSIC packet data): CommCenter builds its RadioModule singleton only when
    // ApplePDPHelperInterface::init finds it; without it the singleton is NULL and the first XPC call that
    // needs it (datamigrator's PerformMigration on a fresh boot) calls through NULL, so CommCenter dies with
    // the call in flight and the first-boot progress bar never finishes.
    // iPhone 4S on iOS 5 (9A334): locationd's libUSBControl (USBQMIControl.cpp notificationThread) asserts
    // gConfig.fBasebandController when TelephonyBasebandController finds no AppleBaseband, so locationd
    // crash-loops and SpringBoard blocks in its com.apple.locationd.synchronous call before it opens the HID
    // services (touch dead). The same empty entry is enough there. iOS 6.1.3 on the 4S asserts the same way
    // (the iPhone 5 on iOS 6 does not, and stays without it). There CommCenter must not see the entry: with
    // an AppleBaseband it drives the modem (get reset, power cycle or reset + HSIC, firmware from
    // /usr/local/standalone/firmware/Baseband, which a rootfs does not have) and, when that fails, crashes on
    // purpose (*(int*)1 = 1; 'creationSuccess' on the reset path). launchd respawns it every ~10 s: twice the
    // boot CPU, UI frames cut by 60%, and on a fresh data partition DataMigrator's WiFi step waits on it
    // (first-boot progress bar). Hidden from CommCenter it takes the no-baseband path, like the iPhone 5.
    const bool n94_ios6 = atoi(profile::os().version) == 6 && !strcmp(profile::dev().id, "n94ap");
    if (profile::dev().abm_baseband && atoi(profile::os().version) == 5)
        kern::iokit::register_service("AppleBaseband", {"AppleBaseband"}, "<dict></dict>");
    if (n94_ios6) kern::iokit::register_service("AppleBaseband", {"AppleBaseband"}, "<dict></dict>", {"CommCenter"});
    // Touch ID (iPhone 5s): biometrickitd's sensor driver and the SEP's matcher (bio/mesa.cpp).
    if (profile::dev().touch_id) bio::register_mesa();
    if (profile::dev().abm_baseband && atoi(profile::os().version) >= 7) {
        kern::iokit::register_service("AppleBaseband", {"AppleBaseband"}, "<dict></dict>");
        kern::iokit::register_service("AppleIPAppender", {"AppleIPAppender"}, "<dict></dict>");
    }
    if (atoi(profile::os().version) >= 13) {
        // APFS volumes expected by iOS 13 fsck / mount / storage daemons (roles match /filesystems/fstab).
        kern::iokit::register_service("System", {"AppleAPFSVolume", "IOMedia"},
            "<dict><key>BSD Name</key><string>disk0s1s1</string><key>Role</key><array><string>System</string></array>"
            "<key>UUID</key><string>11111111-1111-1111-1111-111111111111</string></dict>");
        kern::iokit::register_service("Data", {"AppleAPFSVolume", "IOMedia"},
            "<dict><key>BSD Name</key><string>disk0s1s2</string><key>Role</key><array><string>Data</string></array>"
            "<key>UUID</key><string>22222222-2222-2222-2222-222222222222</string></dict>");
    }

    mem::GuestMem m;
    kern::Vfs vfs;
    vfs.root = root;
    if (stats::on) {
        char rr[PATH_MAX];
        stats::root_real = realpath(root.c_str(), rr) ? rr : root;
        fprintf(stderr, "ios-user: IOSUSER_STATS on (cycle counting, syscall timing, rootfs read log)\n");
    }
    vfs.overlay = overlay;

    kern::Kernel k(vfs, profile::os().table(), trace);
    // Experimental 120 Hz: App Store apps
    // (/var/mobile/Applications) that draw with GL get 60 Hz vsync, so games that step once per frame keep their
    // speed; backboardd, SpringBoard, stock and UIKit-only apps stay at 120. Test switch: PURPLISH_VSYNC_APP_MATCH=
    // <text> also caps GL users whose executable path holds it. The guard clears the hook before `k` goes away.
    // GL presents of the same apps are paced too (gles_pace).
    struct VsyncCapGuard { ~VsyncCapGuard() { g_vsync_caps = false; gfx::set_vsync_cap(nullptr); } } vsync_cap_guard;
    g_vsync_caps = false;
    if (vsync_hz > 60) {
        g_vsync_match = getenv("PURPLISH_VSYNC_APP_MATCH") ?: "";
        g_vsync_caps = true;
        gfx::set_vsync_cap([&k](int pid) -> double {
            std::lock_guard<std::mutex> g(k.ipc.mu);
            kern::Task* t = k.find_task(pid);
            return t && t->gl_used.load(std::memory_order_relaxed) ? vsync_cap_hz(t->exe) : 0;
        });
    }
    // Persistent JIT block cache (cpu/jit_pcache.cpp), A32 and A64: load it, or record system code into it.
    // Each boot: an iOS restart in the app may have turned it off or reset it.
    if (const char* pc = getenv("IOSUSER_JIT_PCACHE"); !(pc && *pc)) cpu::jit_pcache_init("");
    else {
        cpu::jit_pcache_set_filter([]() -> bool {
            kern::Thread* t = kern::Kernel::current();
            if (!t || !t->task) return true;
            const std::string& e = t->task->exe;
            return e.rfind("/Applications/", 0) != 0 && e.rfind("/var/", 0) != 0 && e.rfind("/private/var/", 0) != 0;
        });
        cpu::jit_pcache_init(pc);
    }
    static kern::Kernel* s_pool_k = &k;   // JIT cache full: kill one guest app instead of ending the run
#ifdef OAKNUT_DUAL_MAP
    // IOSUSER_JIT_PROBE=<dir>: the device give-back probe (the iPhone app runs it after the debugger detaches).
    if (const char* pd = getenv("IOSUSER_JIT_PROBE")) purplish_jit_pool_probe(pd);
    // Mac test of the app's pool check (apprt/ios/main.mm), e.g. with PURPLISH_JIT_MODE=flip or mapjit; IOSUSER_JIT_MODE_FAIL=1
    // also runs the MAP_JIT -> dual map fallback.
    if (getenv("IOSUSER_JIT_VERIFY")) {
        purplish_jit_pool_setup_late();   // macOS sets the pool up lazily; the app has it from image init
        const bool ok = purplish_jit_pool_verify(false);
        fprintf(stderr, "[jit] pool check: %s, %s\n", ok ? "runs code" : "FAILED", purplish_jit_mode());
    }
#endif
    cpu::set_pool_victim([](bool suspended_only) { return s_pool_k->kill_for_code_pool(suspended_only); });
#ifdef OAKNUT_DUAL_MAP
    purplish_jit_governor_hooks([](const char* why) { return s_pool_k->relieve_memory_pressure(why); },
                                [](bool suspended_only) { return s_pool_k->kill_for_code_pool(suspended_only); });
#endif
    g_host_pressure = [](const char* why) { return s_pool_k->relieve_memory_pressure(why); };
    g_net_resume = [] { net::network_resume(*s_pool_k); };
    k.registry->load_device_tree(devicetree);
    net::wifi::attach(k);   // net/: entitlement lookups by pid (AppleMobileFileIntegrity)
    cpu::Context ctx;
    std::string err, guest;
    // xnu starts launchd with no environment (load_init_program); launchd then sets USER / HOME / SHELL
    // per job from its UserName (job_postfork_become_user, no overwrite). Our shell-style defaults would
    // reach every app as USER=root HOME=/var/root via SpringBoard, so MobileTerminal ran `login -fp root`.
    if (exe.size() >= 13 && exe.compare(exe.size() - 13, 13, "/sbin/launchd") == 0)
        env.erase(env.begin(), env.begin() + n_default_env);
    if (!k.load_image(m, exe, gargv, env, ctx, err, &guest)) { fprintf(stderr, "ios-user: %s: %s\n", exe.c_str(), err.c_str()); return 1; }
    // /sbin/launchd runs as pid 1 and owns the bootstrap namespace; anything else is a
    // standalone tool (pid 100) talking to the host-side bootstrap stand-in.
    int pid = guest == "/sbin/launchd" ? 1 : 100;
    kern::Task* task = k.create_task(&m, guest, nullptr, pid);
    k.arm_breakpoints(*task);   // IOSUSER_BKPT also for the first process (no-op unless set)
    g_t0 = Clock::now();
    double cpu0 = cpu_seconds();

    // IOSUSER_STATS: "[stats] NAME ..." lines (cumulative; diff them), periodic ticks, exit dump.
    std::atomic<size_t> threads_peak{0};
    auto live_counts = [&](size_t& lt, size_t& lth, uint64_t& mapped) {
        lt = lth = 0; mapped = 0;
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        std::vector<const mem::GuestMem*> seen;
        for (auto& tp : k.tasks)
            if (!tp->zombie) {
                lt++; lth += tp->threads.size();
                if (tp->mem && std::find(seen.begin(), seen.end(), tp->mem) == seen.end()) { seen.push_back(tp->mem); mapped += mapped_guest_pages(*tp->mem); }
            }
        size_t pk = threads_peak.load();
        while (lth > pk && !threads_peak.compare_exchange_weak(pk, lth)) {}
    };
    auto stats_line = [&](const char* kind, const std::string& name, bool full) {
        // Counters first, then the slower walks.
        double wall = since_start(), cpu = cpu_seconds() - cpu0;
        uint64_t ins = stats::insns.load(), sv = stats::svc80.load(), svall = stats::svc.load(), cr = stats::code_reads.load();
        double self = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) / 1e9;
        size_t lt = 0, lth = 0; uint64_t mapped = 0;
        if (full) live_counts(lt, lth, mapped);
        uint64_t fp, rs; host_mem(fp, rs);
        uint64_t rb, rn, rm, rd, rdn; size_t nf;
        {
            std::lock_guard<std::mutex> l(stats::fmu);
            rb = stats::rootfs_bytes; rn = stats::rootfs_reads; rm = stats::rootfs_mmap_bytes; nf = stats::files.size();
            stats::distinct_bytes(rd, rdn);
        }
        fprintf(stderr, "[stats] %s %s wall=%.2f hostcpu=%.2f insns=%llu threads_live=%zu threads_peak=%zu tasks=%zu svc=%llu svc_all=%llu "
                "frames=%llu codewords=%llu threads_created=%zu tasks_created=%zu guest_mapped_4k=%llu footprint_mb=%.1f resident_mb=%.1f "
                "rootfs_bytes=%llu rootfs_mmap_bytes=%llu rootfs_distinct=%llu rootfs_distinct_nommap=%llu rootfs_reads=%llu rootfs_files=%zu statthread_cpu=%.2f glframes=%llu\n",
                kind, name.c_str(), wall, cpu, (unsigned long long)ins, lth, threads_peak.load(), lt, (unsigned long long)sv, (unsigned long long)svall,
                (unsigned long long)gfxDev->frames.load(), (unsigned long long)cr, k.all_threads.size(), k.tasks.size(), (unsigned long long)mapped,
                fp / 1048576.0, rs / 1048576.0, (unsigned long long)rb, (unsigned long long)rm, (unsigned long long)rd, (unsigned long long)rdn,
                (unsigned long long)rn, nf, self, (unsigned long long)gl_frames());
    };
    std::string stats_dir = png_dir.empty() ? std::string(start_cwd) : png_dir;
    auto stats_exit = [&]() {
        static std::atomic<bool> once{false};
        if (!stats::on || once.exchange(true)) return;
        stats_line("mark", "exit", true);
        // Syscalls over 1 ms (duration heuristic), by count.
        std::vector<std::pair<int, int>> v;   // slot, key
        for (int i = 0; i < 1024; i++) if (stats::blocks[i].calls.load()) v.push_back({i, i == 1000 ? -310 : i < 600 ? i : i == 1023 ? 99999 : -(i - 600)});
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return stats::blocks[a.first].slow.load() > stats::blocks[b.first].slow.load(); });
        auto nm = [&](int key) -> std::string {
            if (key == -310) return "mach_msg_trap(rcv)";
            if (key == -31) return "mach_msg_trap(send only)";
            auto& m = key < 0 ? k.table.trap_names : k.table.bsd_names;
            auto it = m.find(key);
            return it != m.end() ? it->second : (key < 0 ? "trap" : "bsd") + std::to_string(key);
        };
        fprintf(stderr, "[stats] syscalls >1ms wall (count, total s) / all calls, top 30:\n");
        for (size_t i = 0; i < v.size() && i < 30; i++) {
            auto& b = stats::blocks[v[i].first];
            fprintf(stderr, "[stats]   %6d %-28s slow=%llu (%.1f s) calls=%llu\n", v[i].second, nm(v[i].second).c_str(), (unsigned long long)b.slow.load(),
                    b.slow_ns.load() / 1e9, (unsigned long long)b.calls.load());
        }
        // Where live threads sit right now (parked threads never return, so timing misses them).
        std::map<int, int> parked;
        std::vector<std::pair<uint64_t, std::string>> per_task;
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu, std::try_to_lock);
            for (auto& tp : k.tasks) {
                if (!tp->zombie) for (auto* th : tp->threads) {
                    int s = th->in_sys.load();
                    if (s >= 0x10000) s -= 0x10000;
                    parked[s]++;
                }
                per_task.push_back({tp->insns.load(), std::to_string(tp->pid) + " " + tp->exe});
            }
        }
        fprintf(stderr, "[stats] live threads by syscall in progress (0 = running guest code):\n");
        for (auto& [s, n] : parked) fprintf(stderr, "[stats]   %6d %-28s %d\n", s, s == -31 ? "mach_msg_trap" : s ? nm(s).c_str() : "-", n);
        std::sort(per_task.rbegin(), per_task.rend());
        if (FILE* f = fopen((stats_dir + "/task-insns.tsv").c_str(), "w")) {
            for (auto& [n, t] : per_task) fprintf(f, "%llu\t%s\n", (unsigned long long)n, t.c_str());
            fclose(f);
        }
        // Rootfs read list (future prefetch list): guest path, bytes read (sum), distinct bytes (4K pages), file size, reads, first byte offset not read past.
        std::lock_guard<std::mutex> l(stats::fmu);
        std::vector<std::pair<uint64_t, std::string>> fl;
        for (auto& [path, r] : stats::files) fl.push_back({r.bytes, path});
        std::sort(fl.rbegin(), fl.rend());
        if (FILE* f = fopen((stats_dir + "/rootfs-reads.tsv").c_str(), "w")) {
            fprintf(f, "# path\tbytes_read\tdistinct_bytes(4K)\tfile_size\treads\tmax_end\tmmap_shared\n");
            uint64_t distinct = 0;
            for (auto& [b, path] : fl) {
                auto& r = stats::files[path];
                uint64_t d = 0;
                for (bool x : r.pages) d += x;
                d = std::min<uint64_t>(d * 4096, std::max<uint64_t>(r.size, 1));
                distinct += d;
                fprintf(f, "%s\t%llu\t%llu\t%llu\t%llu\t%llu\t%d\n", path.c_str(), (unsigned long long)r.bytes, (unsigned long long)d, (unsigned long long)r.size,
                        (unsigned long long)r.reads, (unsigned long long)r.maxend, r.mmap_shared);
            }
            fclose(f);
            fprintf(stderr, "[stats] rootfs: %zu files, %llu bytes read, %llu distinct bytes; list in %s/rootfs-reads.tsv\n", fl.size(),
                    (unsigned long long)stats::rootfs_bytes, (unsigned long long)distinct, stats_dir.c_str());
        }
    };

    auto finish = [&](int code, const char* why) {
        double wall = since_start(), cpu = cpu_seconds() - cpu0;
        fflush(stdout);
        stats_exit();
        cpu::jit_pcache_finish();
        perf::flush_exit();   // IOSUSER_PERF: last [perf] line, pending [jank]s, [perf-hist]
        if (getenv("IOSUSER_DUMP_THREADS")) k.dump_threads();
        size_t live_tasks = 0, live_threads = 0;
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu, std::try_to_lock);
            for (auto& tp : k.tasks)
                if (!tp->zombie) { live_tasks++; live_threads += tp->threads.size(); }
        }
        // tasks/threads: live now; "created" counts every task and thread since boot.
        fprintf(stderr, "ios-user: %s after %.1f s wall, %.1f s cpu (%.0f%% of one core), %llu frames (%llu shown in the window), %zu tasks, %zu threads (%zu tasks, %zu threads created)\n",
                why, wall, cpu, wall > 0 ? 100.0 * cpu / wall : 0.0, (unsigned long long)gfxDev->frames.load(),
                (unsigned long long)disp->framesShown(), live_tasks, live_threads, k.tasks.size(), k.all_threads.size());
        if (!png_dir.empty() && first_frame) disp->savePNG(png_dir + "/last.png");
        fflush(stderr);
        host::api::exiting(code, why);
        if (ios_user_fatal_ui()) {
            // Host app: end every guest task (no CPU left burning), then hand over; the hook does not return.
            // try_lock: finish can be reached with Ipc::mu held (as the live count above assumes).
            {
                std::unique_lock<std::mutex> lk(k.ipc.mu, std::try_to_lock);
                if (lk.owns_lock())
                    for (auto& t : k.tasks)
                        if (!t->zombie) k.exit_task_locked(*t, 0, false);
            }
            ios_user_fatal_hook(code, why);
        }
        // Threads of other tasks may still run or sit in host I/O: leave without destructors.
        _exit(code);
    };

    // Guest shutdown: launchd (pid 1) calls reboot() when "system shutdown" is done.
    // RB_HALT (slide to power off) ends the run, exit 0. RB_AUTOBOOT restarts: the host process
    // re-executes itself with the same arguments (same overlay, so state carries over as on a
    // device); --on-reboot exit ends the run with exit code 3 instead.
    // --on-reboot warm: reboot inside this process. The guest's tasks all end, then (RB_AUTOBOOT, or when the host's
    // ios_user_reboot_hook says so) a fresh /sbin/launchd starts as pid 1 over the same overlay, Kernel, display, IOKit
    // registry, GL host and JIT pool. Runs on its own host thread (on_reboot comes from launchd's own guest thread).
    // The shutdown spinner. A real iPhone shows it once the UI is gone until power off; iOS 6 userland never draws it.
    const int sw = (int)pdev.screen_w, sh = (int)pdev.screen_h;
    const float sscale = pdev.display_scale ? (float)pdev.display_scale : (sw >= 640 ? 2.0f : 1.0f);   // px per pt
    auto start_spinner = [&, disp, sw, sh, sscale] {
        if (spinning.exchange(true)) return;
        spin_t0 = since_start();
        std::thread([&, disp, sw, sh, sscale] {
            std::vector<uint32_t> fb((size_t)sw * sh);
            for (int step = 0;; step++) {
                host::draw_spinner(fb.data(), sw, sh, step, sscale);
                if (!spinning.load(std::memory_order_relaxed)) break;
                disp->present(fb.data(), sw);
                std::this_thread::sleep_for(std::chrono::milliseconds(host::kSpinnerStepMs));
            }
        }).detach();
    };
    // Power off: keep the wheel up a little, as a device does (our shutdown is quicker than a real one).
    auto spinner_before_off = [&] {
        start_spinner();
        double left = spin_t0 + 2.0 - since_start();
        if (left > 0) std::this_thread::sleep_for(std::chrono::duration<double>(left));
    };
    // backboardd exit(0) only happens when it hands off to launchd for a shutdown or restart (a crash is a signal).
    // iOS 8 launchd ends backboardd with SIGTERM during "system shutdown" instead (a crash is SIGABRT / SIGSEGV etc.).
    const bool bb_term_is_shutdown = profile::ios8plus();
    k.on_task_exit = [&, bb_term_is_shutdown](const kern::Task& t) {
        bool down = t.wait_status == 0 || (bb_term_is_shutdown && t.wait_status == 15 /* SIGTERM */);
        if (down && t.exe.size() >= 11 && t.exe.compare(t.exe.size() - 11, 11, "/backboardd") == 0) start_spinner();
    };
    std::atomic<kern::Task*> root_task{task};
    std::atomic<bool> rebooting{false};
    auto warm_reboot = [&](int howto) {
        double t0 = since_start();
        {
            std::lock_guard<std::mutex> lk(k.ipc.mu);
            for (auto& t : k.tasks)
                if (!t->zombie) k.exit_task_locked(*t, 0, false);
        }
        size_t left = 0;
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            auto all_gone = [&] {
                left = 0;
                for (auto& t : k.tasks) left += !t->zombie;
                return left == 0;
            };
            k.ipc.cv.wait_for(lk, std::chrono::seconds(15), all_gone, kern::ipc::WaitPoint::HostMain);
            for (auto& t : k.tasks)
                if (t->zombie) t->reaped = true;   // pid 1 and every other pid free again
        }
        if (left) finish(3, "iOS restart: guest tasks did not end (exit 3)");
        m.clear();   // the first launchd's address space (later ones own theirs: task_died frees it)
        fprintf(stderr, "ios-user: iOS %s: %zu tasks ended in %.2f s\n", (howto & 8) ? "powered off" : "restarting", k.tasks.size(),
                since_start() - t0);
        fflush(stderr);
        if (howto & 8) spinner_before_off();
        if (spinning.exchange(false)) {   // black until the next boot's first frame (the host may show its own page)
            std::this_thread::sleep_for(std::chrono::milliseconds(2 * host::kSpinnerStepMs));
            std::vector<uint32_t> fb((size_t)sw * sh, 0xff000000u);
            disp->present(fb.data(), sw);
        }
        bool again = !(howto & 8);
        if (int h = ios_user_reboot_hook(howto); h >= 0) again = h != 0;   // host app: may wait for the user
        if (!again) finish(0, "iOS powered off");
        // The hook may have replaced the overlay (Erase iPhone): host cwd, whiteout index and seeded files again.
        if (!overlay.empty() && chdir(overlay.c_str()) < 0) perror("chdir overlay");
        vfs.reset_whiteouts();
        seed_overlay_dir();
        net::reseed(overlay);   // Wi-Fi service: an erased overlay has none, and configd would write a DHCP one
        kern::iokit::aks_reboot();   // passcode keybag: locked again, or gone after an erase
        auto nm = std::make_unique<mem::GuestMem>();
        cpu::Context c2;
        std::string e2, g2;
        if (!k.load_image(*nm, exe, gargv, env, c2, e2, &g2)) { fprintf(stderr, "ios-user: %s: %s\n", exe.c_str(), e2.c_str()); finish(1, "restart failed"); }
        kern::Task* nt = k.create_task(nm.get(), g2, nullptr, pid);
        nt->own_mem = std::move(nm);
        k.arm_breakpoints(*nt);
        {
            std::lock_guard<std::mutex> lk(k.ipc.mu);
            root_task = nt;
            rebooting = false;
            k.create_thread(*nt, true, [c2](cpu::Cpu& c) { c.load(c2); });
            k.ipc.cv.notify_all();
        }
        fprintf(stderr, "ios-user: iOS booting again (warm) at %.1f s\n", since_start());
    };
#ifdef IOS_USER_GLES
    if (g_gles) k.on_task_mem_gone = [](mem::GuestMem* m) { g_gles->drop_owner(m); };   // gles_service's opaque
#endif
    k.on_reboot = [&, argv](int howto) {
        g_reboots++;
        if (g_halt_next.exchange(false) && !(howto & 8)) {
            fprintf(stderr, "ios-user: shutdown asked by the host: reboot(0x%x) becomes RB_HALT\n", howto);
            howto |= 8;
        }
        if (reboot_mode == RebootMode::Warm) {
            if (rebooting.exchange(true)) return;
            std::thread(warm_reboot, howto).detach();
            return;   // sys_reboot returns; warm_reboot ends this task with the others
        }
        if (howto & 8) {
            spinner_before_off();
            finish(0, "iOS powered off");
        }
        if (reboot_mode == RebootMode::Exit) finish(3, "iOS restart requested (exit 3)");
        fprintf(stderr, "ios-user: iOS restarting after %.1f s\n", since_start());
        fflush(stdout);
        fflush(stderr);
        for (int fd = 3; fd < 4096; fd++) fcntl(fd, F_SETFD, FD_CLOEXEC);
        char self[PATH_MAX];
        uint32_t sz = sizeof self;
        if (_NSGetExecutablePath(self, &sz) != 0) strlcpy(self, argv[0], sizeof self);
        if (start_cwd[0]) chdir(start_cwd);
        setenv("IOSUSER_RESTARTED", "1", 1);   // the restarted boot ignores --script (no replayed input)
        host::api::restarting();   // API clients reconnect to the same port
        execv(self, argv);
        fprintf(stderr, "ios-user: restart failed: %s\n", strerror(errno));
        finish(3, "iOS restart requested (exit 3)");
    };

    // --api server (host/api.h): input goes through the same callbacks as the window (Touch ID Home included).
    if (!api_spec.empty()) {
        host::api::Config ac;
        size_t colon = api_spec.rfind(':');
        if (colon != std::string::npos) { ac.host = api_spec.substr(0, colon); ac.port = atoi(api_spec.c_str() + colon + 1); }
        else ac.port = atoi(api_spec.c_str());
        if (const char* t = getenv("PURPLISH_API_TOKEN")) ac.token = t;
        ac.parentPid = api_parent;
        ac.profile = profile::current().name();
        ac.scale = pdev.display_scale ? (int)pdev.display_scale : (pdev.screen_w >= 640 ? 2 : 1);
        host::api::Hooks hk;
        hk.input = dcb;
        hk.savePNG = [disp](const std::string& p) { return disp->savePNG(p); };
        hk.quit = [&finish] { finish(0, "api quit"); };
        if (!host::api::start(ac, std::move(hk))) finish(1, "api: cannot start");
    }

    // Host-side restart (Erase iPhone while iOS runs): no guest shutdown, every task just ends. Warm mode only.
    if (reboot_mode == RebootMode::Warm) g_host_reboot = [&](int howto) { k.on_reboot(howto); };
    g_host_shutdown = [&]() -> bool {
        if (rebooting) return false;
        {
            std::lock_guard<std::mutex> lk(k.ipc.mu);
            kern::Task* l = k.find_task(1);
            if (!l || l->zombie || l->exiting) return false;
            g_halt_next = true;
            fprintf(stderr, "ios-user: shutdown asked by the host: SIGTERM to launchd\n");
            k.post_signal(*l, SIGTERM);
        }
        start_spinner();   // at once, as the slider's shutdown shows it (backboardd's SIGTERM exit never starts it on iOS 6)
        unsigned gen = g_reboots.load();
        std::thread([&, gen] {
            std::this_thread::sleep_for(std::chrono::seconds(kShutdownGraceS));
            if (g_reboots.load() != gen || !g_halt_next.exchange(false)) return;   // iOS went down (or was restarted)
            fprintf(stderr, "ios-user: iOS still up %d s after the shutdown request: powering off\n", kShutdownGraceS);
            k.on_reboot(8);
        }).detach();
        return true;
    };

    // PNG dumps (only when the frame count moved) and the input script, off the guest threads.
    std::vector<ScriptCmd> script = script_path.empty() ? std::vector<ScriptCmd>{} : load_script(script_path);
    if (!script_path.empty()) fprintf(stderr, "ios-user: script %s, %zu commands\n", script_path.c_str(), script.size());
    std::thread([&, disp]() {
        size_t next_cmd = 0;
        uint64_t last_frames = 0;
        double next_png = png_every;
        double next_tick = 0.5;
        int png_n = 0;
        auto touch = [&](hid::Phase p, int x, int y) { hidDev->touch(p, x, y); };
        unsigned intervalTick = 0;
        bool motionOn = false;   // script `motion`: resend the held sample every glue tick (50 Hz)
        float motionV[9] = {};
        // N fingers moving together from (x0,y0) to (x1,y1) each over ms: one HID frame per step.
        struct Path { int x0, y0, x1, y1; };
        auto multi = [&](const std::vector<Path>& ps, int ms) {
            int steps = std::max(2, ms / 16);
            auto frame = [&](hid::Phase ph, int s) {
                std::vector<hid::Contact> cs;
                for (size_t i = 0; i < ps.size(); i++)
                    cs.push_back({100 + i, ph, (float)(ps[i].x0 + (ps[i].x1 - ps[i].x0) * s / steps),
                                  (float)(ps[i].y0 + (ps[i].y1 - ps[i].y0) * s / steps)});
                hidDev->touches(cs);
            };
            frame(hid::Phase::Began, 0);
            for (int s = 1; s <= steps; s++) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms / steps));
                frame(hid::Phase::Moved, s);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            frame(hid::Phase::Ended, steps);
        };
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            double t = since_start();
            if (motion_sensors() && ++intervalTick % 25 == 1) {   // guest ReportInterval -> hid (0.5 s poll)
                std::lock_guard<std::mutex> g(k.ipc.mu);
                std::vector<kern::iokit::Entry*> st{k.registry->root()};
                while (!st.empty()) {
                    kern::iokit::Entry* e = st.back();
                    st.pop_back();
                    for (auto& c : e->children) st.push_back(c.get());
                    bool acc = e->name == hid::kAccelClass, gyr = e->name == hid::kGyroClass, mag = e->name == hid::kCompassClass;
                    if (!acc && !gyr && !mag) continue;
                    const kern::iokit::Value* v = e->props.get("ReportInterval");
                    hid::Sensor s = gyr ? hid::Sensor::Gyro : mag ? hid::Sensor::Compass : hid::Sensor::Accel;
                    uint32_t us = v && v->kind == kern::iokit::Value::Number ? (uint32_t)v->num : 0;
                    hidDev->setReportInterval(s, us);
                    disp->motionWanted((int)s, us);   // iPhone app: run that CoreMotion sensor only while wanted
                }
            }
            if (motionOn) {
                hidDev->motion(hid::Sensor::Accel, motionV[0], motionV[1], motionV[2]);
                hidDev->motion(hid::Sensor::Gyro, motionV[3], motionV[4], motionV[5]);
                hidDev->motion(hid::Sensor::Compass, motionV[6], motionV[7], motionV[8]);
            }
            // Debug (IOSUSER_SCRIPT_LIVE=<file>): lines appended to that file ("cmd args", no time) run at once.
            static const char* live = getenv("IOSUSER_SCRIPT_LIVE");
            static std::streamoff live_off = 0;
            if (live && intervalTick % 10 == 0) {
                std::ifstream lf(live);
                lf.seekg(live_off);
                std::string line;
                while (lf.good() && std::getline(lf, line)) {
                    if (lf.eof()) break;   // partial last line: read it next time
                    live_off = lf.tellg();
                    std::istringstream ss(line);
                    ScriptCmd c; c.t = 0;
                    std::string w;
                    while (ss >> w) c.w.push_back(w);
                    if (!c.w.empty()) script.insert(script.begin() + next_cmd, c);
                }
            }
            while (next_cmd < script.size() && script[next_cmd].t <= t) {
                auto& w = script[next_cmd++].w;
                fprintf(stderr, "[glue] %.2f s script: %s%s%s\n", t, w[0].c_str(), w.size() > 1 ? " " : "", w.size() > 1 ? w[1].c_str() : "");
                auto num = [&](size_t j, int d) { return j < w.size() ? atoi(w[j].c_str()) : d; };
                if (w[0] == "tap") {
                    touch(hid::Phase::Began, num(1, 320), num(2, 480));
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                    touch(hid::Phase::Ended, num(1, 320), num(2, 480));
                } else if (w[0] == "hold") {   // hold x y [ms]: a long press (one finger down, still, then up)
                    touch(hid::Phase::Began, num(1, 320), num(2, 480));
                    std::this_thread::sleep_for(std::chrono::milliseconds(num(3, 1500)));
                    touch(hid::Phase::Ended, num(1, 320), num(2, 480));
                } else if (w[0] == "jtap") {   // jtap x y [n]: a finger tap: n Moved at 8 ms, +-1 px jitter
                    int x = num(1, 320), y = num(2, 480), n = num(3, 20);
                    touch(hid::Phase::Began, x, y);
                    for (int s = 0; s < n; s++) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(8));
                        touch(hid::Phase::Moved, x + (s % 3) - 1, y + ((s / 3) % 3) - 1);
                    }
                    touch(hid::Phase::Ended, x, y);
                } else if (w[0] == "swipe") {
                    int x0 = num(1, 115), y0 = num(2, 863), x1 = num(3, 600), y1 = num(4, 863), ms = num(5, 400);
                    int steps = std::max(2, ms / 16);
                    touch(hid::Phase::Began, x0, y0);
                    for (int s = 1; s <= steps; s++) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(ms / steps));
                        touch(hid::Phase::Moved, x0 + (x1 - x0) * s / steps, y0 + (y1 - y0) * s / steps);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    touch(hid::Phase::Ended, x1, y1);
                } else if (w[0] == "pinch") {   // pinch cx cy r0 r1 [ms] [deg]: two fingers at cx,cy +- r, r0 -> r1
                    int cx = num(1, 320), cy = num(2, 480), r0 = num(3, 60), r1 = num(4, 200), ms = num(5, 500);
                    double a = num(6, 45) * M_PI / 180, dx = cos(a), dy = sin(a);
                    multi({{cx - (int)(r0 * dx), cy - (int)(r0 * dy), cx - (int)(r1 * dx), cy - (int)(r1 * dy)},
                           {cx + (int)(r0 * dx), cy + (int)(r0 * dy), cx + (int)(r1 * dx), cy + (int)(r1 * dy)}}, ms);
                } else if (w[0] == "swipe2" && w.size() >= 9) {   // swipe2 ax0 ay0 ax1 ay1 bx0 by0 bx1 by1 [ms]
                    multi({{num(1, 0), num(2, 0), num(3, 0), num(4, 0)}, {num(5, 0), num(6, 0), num(7, 0), num(8, 0)}},
                          num(9, 400));
                } else if (w[0] == "tap2" && w.size() >= 5) {   // tap2 ax ay bx by: two-finger tap
                    multi({{num(1, 0), num(2, 0), num(1, 0), num(2, 0)}, {num(3, 0), num(4, 0), num(3, 0), num(4, 0)}}, 50);
                } else if (w[0] == "motion") {   // motion AX AY AZ [GX GY GZ [MX MY MZ]] (g, rad/s, µT; device frame) | motion off
                    motionOn = !(w.size() > 1 && w[1] == "off");
                    for (int i = 0; i < 9; i++) motionV[i] = (size_t)(i + 1) < w.size() ? (float)atof(w[i + 1].c_str()) : 0;
                } else if (w[0] == "battery" && w.size() > 1) {   // battery PCT [unplugged|charging|full]
                    std::string st = w.size() > 2 ? w[2] : "unplugged";
                    kern::iokit::set_host_battery(atoi(w[1].c_str()), st == "charging", st != "unplugged");
                } else if (w[0] == "button" && w.size() > 1) {
                    hid::Button b = w[1] == "power" ? hid::Button::Power : w[1] == "volup" ? hid::Button::VolumeUp
                                  : w[1] == "voldown" ? hid::Button::VolumeDown : hid::Button::Home;
                    hidDev->button(b, true);
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::max(20, num(2, 100))));
                    hidDev->button(b, false);
                } else if (w[0] == "ringer" && w.size() > 1) {   // ringer <0|1>: switch level as the HID value
                    hidDev->button(hid::Button::Ringer, w[1] != "0");
                } else if (w[0] == "hometouch") {   // hometouch [ms]: a touch on the Home button as a host UI sends it
                    auto press = [&](bool d) { hidDev->button(hid::Button::Home, d); };
                    bio::home_touch(true, press);
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::max(20, num(1, 150))));
                    bio::home_touch(false, press);
                } else if (w[0] == "finger" && w.size() > 1) {   // finger on|off|known|unknown: Touch ID sensor (bio/mesa.cpp)
                    if (w[1] == "on" || w[1] == "off") bio::finger(w[1] == "on");
                    else bio::set_finger_known(w[1] == "known");
                } else if (w[0] == "png" && w.size() > 1 && !png_dir.empty()) {
                    disp->savePNG(png_dir + "/" + w[1] + ".png");
                } else if (w[0] == "shutdown") {   // what the app's Shut Down does: SIGTERM to launchd, its reboot() halts
                    if (!ios_user_request_shutdown()) fprintf(stderr, "[glue] shutdown: not now\n");
                } else if (w[0] == "poweroff") {   // test hook: reboot(RB_HALT) at the end of a shutdown
                    k.on_reboot(8);
                } else if (w[0] == "restart") {   // test hook: what launchd's reboot(RB_AUTOBOOT) does at the end of a shutdown
                    k.on_reboot(0);
                } else if (w[0] == "kill" && w.size() > 1) {   // test hook: kill <exe substring> [sig, default 9]
                    int sig = num(2, 9);
                    std::lock_guard<std::mutex> g(k.ipc.mu);
                    for (auto& tp : k.tasks)
                        if (!tp->zombie && !tp->exiting && tp->exe.find(w[1]) != std::string::npos) {
                            fprintf(stderr, "[glue] kill pid %d (%s) sig %d\n", tp->pid, tp->exe.c_str(), sig);
                            k.post_signal(*tp, sig);
                        }
                } else if (w[0] == "pressure") {   // test hook: what the iPhone app does on background / memory warning
                    poolstat_glue("before pressure");
                    k.relieve_memory_pressure("script");
                } else if (w[0] == "trim") {   // test hook: the iPhone app's malloc trim after `pressure`
                    size_t got = malloc_zone_pressure_relief(nullptr, 0);
                    fprintf(stderr, "[glue] malloc_zone_pressure_relief: %.1f MB\n", got / 1048576.0);
                } else if (w[0] == "netresume") {   // test hook: what the iPhone app does back in the foreground
                    net::network_resume(k);
                } else if (w[0] == "poolstat") {
                    poolstat_glue(w.size() > 1 ? w[1].c_str() : "-");
                } else if (w[0] == "mark") {   // IOSUSER_STATS: one cumulative [stats] line
                    if (stats::on) stats_line("mark", w.size() > 1 ? w[1] : "-", true);
                } else if (w[0] == "taskinsns") {   // IOSUSER_STATS: cumulative guest insns per task (diff two for an idle window)
                    std::lock_guard<std::mutex> g(k.ipc.mu);
                    for (auto& tp : k.tasks)
                        fprintf(stderr, "[taskinsns] %s %d %llu %s%s\n", w.size() > 1 ? w[1].c_str() : "-", tp->pid,
                                (unsigned long long)tp->insns.load(), tp->exe.c_str(), tp->zombie ? " (zombie)" : "");
                } else if (w[0] == "memscan") {   // IOSUSER_STATS: physical page census (slow, holds ipc.mu)
                    if (stats::on) {
                        stats_line("mark", (w.size() > 1 ? w[1] : std::string("-")) + "-memscan", true);
                        std::lock_guard<std::mutex> g(k.ipc.mu);
                        stats_memscan(k, w.size() > 1 ? w[1].c_str() : "-");
                    }
                } else if (w[0] == "quit") {
                    finish(0, "script quit");
                }
                auto st = hidDev->stats();
                fprintf(stderr, "[glue] hid: %llu enqueued, %llu dropped, %llu notified, %llu without client\n",
                        (unsigned long long)st.enqueued, (unsigned long long)st.dropped, (unsigned long long)st.notified,
                        (unsigned long long)st.noClient);
            }
            {   // hid counters every 5 s when they change (the iPhone app's run.log has no script lines)
                static double next_hid = 5;
                static uint64_t last_enq = 0, last_drop = 0;
                if (t >= next_hid) {
                    next_hid = t + 5;
                    auto st = hidDev->stats();
                    if (st.enqueued != last_enq || st.dropped != last_drop) {
                        last_enq = st.enqueued, last_drop = st.dropped;
                        fprintf(stderr, "[glue] %.1f s hid: %llu enqueued, %llu dropped, %llu notified\n", t,
                                (unsigned long long)st.enqueued, (unsigned long long)st.dropped,
                                (unsigned long long)st.notified);
                    }
                }
            }
            if (stats::on && t >= next_tick) {   // IOSUSER_STATS: every 0.5 s
                next_tick += 0.5;
                stats_line("tick", "-", true);
            }
            if (!png_dir.empty() && png_every > 0 && t >= next_png) {
                next_png += png_every;
                uint64_t f = gfxDev->frames.load();
                if (f != last_frames) {
                    last_frames = f;
                    char name[64];
                    snprintf(name, sizeof name, "/frame-%04d-%06.1fs.png", png_n++, t);
                    disp->savePNG(png_dir + name);
                }
            }
            if (seconds > 0 && t >= seconds) finish(0, "time limit");
        }
    }).detach();

    // The root guest thread runs on its own host thread like every other guest thread; the host
    // main thread belongs to AppKit. Guest code never assumes it runs on the host main thread.
    {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        k.create_thread(*task, true, [ctx](cpu::Cpu& c) { c.load(ctx); });
    }
    auto wait_guest = [&] {
        {
            std::unique_lock<std::mutex> lk(k.ipc.mu);
            // The guest main thread may leave early (bsdthread_terminate); the task lives until exit().
            k.ipc.cv.wait(lk, [&] { return root_task.load()->zombie && !rebooting; }, kern::ipc::WaitPoint::HostMain);
        }
        int st = root_task.load()->wait_status;
        int code = (st & 0x7f) ? 128 + (st & 0x7f) : (st >> 8) & 0xff;
        char why[64];
        snprintf(why, sizeof why, "guest exited with %d", code);
        finish(code, why);
    };
    if (headless) {
        wait_guest();
    } else {
        std::thread(wait_guest).detach();
        display->run();  // until the window closes (or quit())
        finish(0, "window closed");
    }
    return 0;
}
