// Purplish iOS app wrapper: runs the usermode emulator (libios-user.a, entry ios_user_main) on a
// background thread and shows its screen view. JIT: the emulator's dual-mapped code pool
// (native/cpu/dual_map.cpp) is prepared through the debugger handshake (brk #0xf00d, x16=1) while
// apprt/ios/run.sh's lldb (tools/ios-jit-probe/jit26.py) is attached. That first pool alloc happens in
// dynarmic's spin_lock_arm64.cpp static initializer, so early_ctor() (first initializer in the image)
// blocks until the debugger is attached (up to 15 s; without it a SIGTRAP handler steps over the brk and the emulator is not started). After
// main() the app asks the debugger to detach (x16=0) and only then starts the emulator.
// Free-team signing: get-task-allow only. PURPLISH_NO_WAIT=1 skips the wait (debugging only).
//
// Launch environment (devicectl -e / run.sh):
//   PURPLISH_POOL_MB   JIT pool size in MB (default: purplish.env, else auto_pool_mb() from RAM; 384 on 8 GB)
//   PURPLISH_IDLE_S    seconds to idle after detach before starting the guest (default 6; time spent waiting
//                      for the device pick counts toward it)
//   PURPLISH_AUTOSTART 1 = boot mode starts without waiting for the device pick (test mode and
//                      PURPLISH_SCRIPT runs always start at once)
//   PURPLISH_ARGS      test mode: guest command line run from Documents/root (e.g. /usr/local/bin/threadstate)
//                      unset/empty = boot mode: /sbin/launchd from the iOS 6.1.3 package
//   PURPLISH_ROOTFS    boot mode package source:
//                      ipsw (default) = built by the app from Apple's IPSW (native/ipsw build_package) into
//                        "Library/Application Support/purplish/ios6-ipsw". Missing: the startup page offers the
//                        download before JIT. Documents/iPhone3,1_6.1.3_10B329_Restore.ipsw is used instead of
//                        the download when present; PURPLISH_IPSW=<url or path> overrides both.
//                      pushed = pre-made package (PURPLISH_PKG, default "Library/Application Support/purplish/ios6",
//                        pushed by ios-device-rootfs/tools/push.sh), for testing
//   PURPLISH_NET       --net (default on: --net off also drops the AMFI IOKit service, net.cpp:335);  PURPLISH_PNG_EVERY  seconds between Documents/png/ frames (default 0 = none)
//   PURPLISH_PROFILE   --profile value (default ios6.1.3)
//   PURPLISH_GL        boot mode --gl on|off (default on; only has an effect when libios-user.a was built with
//                      IOS_USER_GLES=ON: guest GL on the phone GPU through EAGL, blocked while the app is not active)
//   PURPLISH_PERF      1 = frame-time/jank logger (native/host/perf.h) to Documents/perf.log, plus per-thread CPU,
//                      thermal state and QoS lines from this file (sets IOSUSER_PERF / IOSUSER_PERF_LOG)
//   PURPLISH_SCRIPT    boot mode: file name in Documents/ passed as --script (input script, native/main.cpp)
//   PURPLISH_GLPROBE   1 = run the GL host self-test (native/gles gles_selftest, EAGL) first, log "GLPROBE: ..." to
//                      run.log, then exit; 2 = the same, then carry on. Needs the app built with ${EMU_BUILD}/gles.
// Files in the app container (Documents/): root/ (dyld, shared cache, test binaries; pushed by run.sh),
// overlay/ (fresh every launch), run.log (emulator + guest stdout/stderr, app log lines),
// footprint.log (phys_footprint and os_proc_available_memory every 5 s).
// IPA installs: Library/Application Support/purplish/ipa-queue (picked, not yet handed to iOS), then the overlay's
// /private/var/mobile/Media/Purplish (inbox/, status, log; see apprt/ios/guest/appinstalld.c).
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#include <errno.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <crt_externs.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <os/proc.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <spawn.h>
#include <algorithm>
#include <atomic>
#include <malloc/malloc.h>
#include <mutex>
#include <unordered_map>
#include <sys/ucontext.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <thread>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include "ipsw.h"   // native/ipsw: IPSW -> package
#include "../shared/ipa_server.h"   // apprt/shared: App Store-style IPA installs
#include "../shared/store_server.h"   // apprt/shared: backend for the stock App Store app
#ifdef PURPLISH_HAVE_GLES_SELFTEST
#include "gles_selftest.h"
#endif
#ifdef PURPLISH_HAVE_GLES
extern "C" void gles_host_set_app_active(int active);   // native/gles/src/host.cpp: GL gate while not active
#endif

int ios_user_main(int argc, char** argv);   // native/main.cpp (main renamed), C++ linkage
extern "C" UIView* purplish_make_screen_view(void);
extern "C" void purplish_button(int b, bool down);
extern "C" bool oaknut_dual_map_alloc(size_t size, const void* near_hint, void** rx, void** rw);
extern "C" void oaknut_dual_map_free(void* rx, void* rw, size_t size);
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size);
extern "C" bool purplish_jit_pool_setup_late(void);   // native/cpu/dual_map.cpp
extern "C" bool purplish_jit_pool_verify(bool reprepare);   // native/cpu/dual_map.cpp
extern "C" void purplish_jit_pool_probe(const char* docs);   // native/cpu/dual_map.cpp
extern "C" const char* purplish_jit_mode(void);   // native/cpu/dual_map.cpp
extern "C" const char* purplish_jit_mode_reason(void);   // native/cpu/dual_map.cpp
namespace perf {   // native/host/perf.h (not on this target's include path)
extern bool on;
void init();
void note(const char* line);
void set_line_extra(void (*fn)(char* buf, size_t n));
}

extern "C" __attribute__((noinline, naked)) void purplish_jit_detach(void) {
    __asm__ volatile("mov x16, #0\n brk #0xf00d\n ret\n");
}

/// "this iPhone" / "this iPad", for messages about the host.
static const char *host_name() {
    // Not UIDevice: LOG runs off the main thread. hw.machine is "iPad14,1", "iPhone12,1", ...
    static const bool pad = [] {
        char m[64] = {0}; size_t n = sizeof(m) - 1;
        return sysctlbyname("hw.machine", m, &n, nullptr, 0) == 0 && strncmp(m, "iPad", 4) == 0;
    }();
    return pad ? "this iPad" : "this iPhone";
}

static std::string g_docs;
static double g_t0;
// Startup state for the SwiftUI layer (Bridge.swift polls it 4x a second, not per log line).
// UI_READY: JIT done, waiting for the user to pick the device in the startup list (purplish_start).
// UI_NEED_ROOTFS: no iOS package yet, waiting for purplish_rootfs_build(); UI_INSTALLING: building it.
enum { UI_FAILED = -1, UI_STARTING = 0, UI_JIT = 1, UI_PREPARING = 2, UI_BOOTING = 3, UI_READY = 5,
       UI_NEED_ROOTFS = 6, UI_INSTALLING = 7, UI_PRIMING = 8, UI_OFF = 9 };
// UI_OFF: iOS was powered off (slide to power off); the app shows the startup page and waits for the device pick to
// boot it again in this process (ios_user_reboot_hook, ios-user --on-reboot warm).
// UI_PRIMING: first boot of a new iOS install, run hidden behind the startup page (see prime_thread).
static std::atomic<int> g_ui_phase{UI_STARTING};
static std::atomic<bool> g_start_picked{false};
extern "C" void purplish_start(void) {
    g_start_picked = true;
    // Report the boot at once: the UI sets .booting itself on the tap, and a poll before the wait loop sees the pick
    // (up to 50 ms) read READY/OFF and dropped the boot logo for a tick (black flash on the 3D phone).
    int ph = UI_READY;
    if (!g_ui_phase.compare_exchange_strong(ph, UI_BOOTING)) { ph = UI_OFF; g_ui_phase.compare_exchange_strong(ph, UI_BOOTING); }
}
static std::mutex g_ui_mu;
static std::string g_ui_status;
extern "C" int purplish_ui_poll(char* buf, size_t n) {
    std::lock_guard<std::mutex> lk(g_ui_mu);
    strlcpy(buf, g_ui_status.c_str(), n);
    return g_ui_phase.load();
}
extern "C" void* purplish_make_root_vc(void);   // Bridge.swift (retained UIHostingController)

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void footprint(double* fp_mb, double* avail_mb) {
    task_vm_info_data_t ti; mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
    *fp_mb = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&ti, &c) == KERN_SUCCESS ? ti.phys_footprint / 1048576.0 : -1;
    *avail_mb = os_proc_available_memory() / 1048576.0;
}

// App log line: to run.log (stderr is dup'ed there) with a timestamp, and to the status label.
static void LOG(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void LOG(const char* fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    fprintf(stderr, "[app %7.2f] %s\n", now_s() - g_t0, buf);
    std::lock_guard<std::mutex> lk(g_ui_mu);
    g_ui_status = buf;
}
// Log line for run.log only: housekeeping that must not replace the status shown in the app.
static void LOG_QUIET(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void LOG_QUIET(const char* fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    fprintf(stderr, "[app %7.2f] %s\n", now_s() - g_t0, buf);
}

static void footprint_line(const char* tag) {
    double fp, av; footprint(&fp, &av);
    if (FILE* f = fopen((g_docs + "/footprint.log").c_str(), "a")) {
        fprintf(f, "t=%.1f s phys_footprint=%.1f MB os_proc_available_memory=%.1f MB%s%s\n", now_s() - g_t0, fp, av,
                tag ? " " : "", tag ? tag : "");
        fclose(f);
    }
    fprintf(stderr, "[app %7.2f] footprint %.1f MB, available %.1f MB%s%s\n", now_s() - g_t0, fp, av, tag ? " " : "", tag ? tag : "");
}

// Background / memory warning: a suspended app is jetsammed by footprint, so shrink it first. The guest kills the
// apps it has suspended (as jetsam would) and its running apps get a memory warning; their freed frames go back
// to the host (MADV_FREE_REUSABLE, out of phys_footprint at once). Off the main thread: it takes the kernel lock.
extern "C" int ios_user_memory_pressure(const char* why);   // native/main.cpp
extern "C" void ios_user_pool_line(char* buf, size_t n);
extern "C" void ios_user_network_resume(void);   // native/main.cpp
static void relieve_memory(const char* why) {
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) return;
    __block UIBackgroundTaskIdentifier bt = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"memory" expirationHandler:^{
        [UIApplication.sharedApplication endBackgroundTask:bt]; bt = UIBackgroundTaskInvalid;
    }];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        char b[256], tag[300];
        ios_user_pool_line(b, sizeof b);
        snprintf(tag, sizeof tag, "%s: before (%s)", why, b);
        footprint_line(tag);
        int killed = ios_user_memory_pressure(why);
        if (killed >= 0) {
            usleep(2500 * 1000);   // killed tasks unmap and apps drop caches on their own threads
            // Host heap: libmalloc keeps freed large blocks and empty regions (tens of MB after the kills).
            size_t trimmed = malloc_zone_pressure_relief(nullptr, 0);
            ios_user_pool_line(b, sizeof b);
            snprintf(tag, sizeof tag, "%s: after, %d suspended app(s) killed, malloc trim %.1f MB (%s)", why, killed,
                     trimmed / 1048576.0, b);
            footprint_line(tag);
        }
        busy = false;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (bt != UIBackgroundTaskInvalid) { [UIApplication.sharedApplication endBackgroundTask:bt]; bt = UIBackgroundTaskInvalid; }
        });
    });
}

static bool is_traced(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    struct kinfo_proc kp; size_t n = sizeof kp;
    return sysctl(mib, 4, &kp, &n, NULL, 0) == 0 && (kp.kp_proc.p_flag & 0x800);   // P_TRACED
}

extern "C" int csops(pid_t pid, unsigned int ops, void* useraddr, size_t usersize);
extern "C" bool purplish_jit_granted(void);   // native/cpu/dual_map.cpp
static bool cs_debugged(void) {   // CS_DEBUGGED: StikJIT says wait for it before any brk
    uint32_t f = 0;
    return csops(getpid(), 0 /* CS_OPS_STATUS */, &f, sizeof f) == 0 && (f & 0x10000000u);
}

static std::string env_or(const char* k, const char* d) { const char* v = getenv(k); return v && *v ? v : d; }

// Launch-time JIT state, filled by early_ctor() (runs before every other static initializer in the
// image because main.mm is linked first). dynarmic's spin_lock_arm64.cpp builds a CodeBlock in a static
// initializer, so the first oaknut_dual_map_alloc (Pool::setup -> brk #0xf00d x16=1) happens during
// image init, before main(): the debugger must already be attached then.
static double g_ctor_t, g_ctor_fp, g_ctor_av, g_main_t, g_main_fp, g_main_av;
static bool g_ctor_traced;
static void stage(const char* s);                       // Documents/stage.log step trail (below)
static const char kLaunchOk[] = "launch ok";            // stage.log: start-up done (see stage_start)
static bool g_safe_start = false;                        // the previous launch died while starting
static char g_selfjit[96] = "self-jit: not tried";   // try_self_jit result, logged to run.log from didFinishLaunching
static char g_pool_why[96];                              // how early_ctor picked the pool size
static char g_pool_mb[16];   // plain array: set before this file's own C++ global init could run

extern "C" int purplish_pkg_fixup(const char* pkg, FILE* log);          // apprt/ios/pkg_tool.c
extern "C" int purplish_pkg_check(const char* pkg, int n, FILE* log);
extern "C" uint64_t purplish_frames_presented(void);                   // native/host/display_ios.mm

// ---- iOS package source (PURPLISH_ROOTFS) ----
static bool rootfs_pushed(void) { return env_or("PURPLISH_ROOTFS", "ipsw") == "pushed"; }

// Guest binaries in the bundle (<name>.guest: armv6/armv7 Mach-Os with their own ldid signatures) are stored behind
// a 16-byte header (CMakeLists.txt), so they are not Mach-O files at rest. Sideload re-signers (AirSign, LiveContainer,
// ...) re-sign every Mach-O in an IPA and fail on 32-bit ARM ("Failed to re-sign embedded frameworks"), and a re-sign
// would also replace the ldid signature that carries appinstalld's entitlements. Returns a path to the plain binary:
// unwrapped once into Library/Caches/purplish-guest (again when the bundle copy changes), or the bundle file itself
// when it has no header (older builds). Empty when the resource is missing.
static const char kGuestMagic[16] = {'P', 'U', 'R', 'P', 'L', 'I', 'S', 'H', '-', 'G', 'U', 'E', 'S', 'T', '1', '\n'};
static bool same_file_bytes(const std::string& a, const std::string& b) {
    std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
    if (!fa || !fb) return false;
    std::string da((std::istreambuf_iterator<char>(fa)), {}), db((std::istreambuf_iterator<char>(fb)), {});
    return da == db;
}
static std::string guest_resource(NSString* name) {
    NSString* p = [NSBundle.mainBundle pathForResource:name ofType:@"guest"];
    if (!p) return "";
    std::string src = p.UTF8String;
    FILE* f = fopen(src.c_str(), "rb");
    if (!f) return "";
    char h[16];
    if (fread(h, 1, 16, f) != 16 || memcmp(h, kGuestMagic, 16) != 0) { fclose(f); return src; }
    struct stat ss;
    fstat(fileno(f), &ss);
    std::string dir = std::string(NSHomeDirectory().UTF8String) + "/Library/Caches/purplish-guest";
    std::string out = dir + "/" + name.UTF8String;
    struct stat os;
    if (stat(out.c_str(), &os) == 0 && os.st_size == ss.st_size - 16 && os.st_mtime >= ss.st_mtime) { fclose(f); return out; }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    std::string tmp = out + ".part";
    FILE* o = fopen(tmp.c_str(), "wb");
    bool ok = o != nullptr;
    char buf[65536];
    size_t n;
    while (ok && (n = fread(buf, 1, sizeof buf, f)) > 0) ok = fwrite(buf, 1, n, o) == n;
    ok = ok && !ferror(f);
    fclose(f);
    if (o && fclose(o) != 0) ok = false;
    if (!ok || rename(tmp.c_str(), out.c_str()) != 0) {
        unlink(tmp.c_str());
        LOG("guest %s: unpack failed (%s)", name.UTF8String, strerror(errno));
        return "";
    }
    chmod(out.c_str(), 0755);
    return out;
}
// Device picked in the UI (purplish_set_profile, before boot only): the --profile and the per-board package.
static std::mutex g_profile_mu;
static std::string g_profile;                        // empty: PURPLISH_PROFILE (launch env, purplish.env), else ios6.1.3
static std::atomic<bool> g_profile_changed{false};   // set by the UI; ends the pre-boot waits so they check again
static bool g_profile_fixed = false;                 // under g_profile_mu: booting, the device can no longer change
static std::string profile_name(void) {
    std::lock_guard<std::mutex> lk(g_profile_mu);
    return g_profile.empty() ? env_or("PURPLISH_PROFILE", "ios8.0:n51ap") : g_profile;
}
extern "C" bool purplish_set_profile(const char* p) {
    if (!p || !ipsw::known_firmware(p)) return false;
    std::lock_guard<std::mutex> lk(g_profile_mu);
    int ph = g_ui_phase.load();
    if (g_profile_fixed || ph == UI_INSTALLING || ph == UI_PRIMING) return false;
    if (g_profile != p) { g_profile = p; g_profile_changed = true; }
    return true;
}
// Ends the pre-boot wait. False when the device changed meanwhile: wait again, for that device's package.
static bool fix_profile(void) {
    std::lock_guard<std::mutex> lk(g_profile_mu);
    if (g_profile_changed) return false;
    g_profile_fixed = true;
    return true;
}
// iOS powered off: the device may change again (purplish_set_profile in UI_OFF).
static void unfix_profile(void) {
    std::lock_guard<std::mutex> lk(g_profile_mu);
    g_profile_changed = false;
    g_profile_fixed = false;
}
static std::atomic<bool> g_switched{false};   // a device switch started this run: no start-up idle
// iPhone 4 (first row of the OS) keeps "ios6-ipsw"; other boards get "ios6-ipsw-<board>" (PURPLISH_PROFILE ios6.1.3:n41ap).
// "ios<major>-ipsw" for the OS's first row (iPhone 4): ios6-ipsw, ios7-ipsw; other boards add "-<board>".
static std::string pkg_suffix(void) {
    std::string p = profile_name();
    const ipsw::Firmware* fw = ipsw::known_firmware(p);
    return fw && fw != ipsw::known_firmware(p.substr(0, p.find(':'))) ? std::string("-") + fw->board : "";
}
// Package dir of any profile (Settings > Storage lists every installed iOS, not only the picked one).
static std::string pkg_dir_for(const std::string& p) {
    const ipsw::Firmware* fw = ipsw::known_firmware(p);
    std::string suf = fw && fw != ipsw::known_firmware(p.substr(0, p.find(':'))) ? std::string("-") + fw->board : "";
    return std::string(NSHomeDirectory().UTF8String) + "/Library/Application Support/purplish/ios" +
           ipsw::package_os_tag(fw) + "-ipsw" + suf;
}
static std::string os_major(void) {
    const ipsw::Firmware* fw = ipsw::known_firmware(profile_name());
    return fw ? std::string(fw->version, strcspn(fw->version, ".")) : "6";
}
static bool is_ios6(void) { return os_major() == "6"; }
static std::string ipsw_pkg_dir(void) {
    return std::string(NSHomeDirectory().UTF8String) + "/Library/Application Support/purplish/ios" + ipsw::package_os_tag(ipsw::known_firmware(profile_name())) + "-ipsw" + pkg_suffix();
}

static std::atomic<bool> g_build_requested{false};
static std::atomic<double> g_build_progress{0};
extern "C" void purplish_rootfs_build(void) { g_build_requested = true; }
extern "C" double purplish_rootfs_progress(void) { return g_build_progress.load(); }

// The IPSW to build from: PURPLISH_IPSW (URL, absolute path or Documents-relative), else the IPSW in
// Documents/ under its Apple file name (copied in with Finder/Files: no download), else Apple's CDN.
static std::string ipsw_source(const ipsw::Firmware* fw, bool* local) {
    std::string s = env_or("PURPLISH_IPSW", "");
    if (!s.empty()) {
        *local = s.compare(0, 4, "http") != 0;
        return *local && s[0] != '/' ? g_docs + "/" + s : s;
    }
    std::string docs = g_docs + "/" + fw->filename;
    if (access(docs.c_str(), R_OK) == 0) { *local = true; return docs; }
    *local = false;
    return fw->url;
}

// Builds the ipsw package (blocking, emulator thread). Phase UI_INSTALLING with progress; false = failed (status says why).
static bool build_ipsw_package(void) {
    const ipsw::Firmware* fw = ipsw::known_firmware(profile_name());
    if (!fw) { LOG("No IPSW is known for profile %s.", profile_name().c_str()); return false; }
    bool local = false;
    std::string src = ipsw_source(fw, &local);
    std::string pkg = ipsw_pkg_dir();
    NSString* parent = [NSString stringWithUTF8String:pkg.substr(0, pkg.rfind('/')).c_str()];
    [NSFileManager.defaultManager createDirectoryAtPath:parent withIntermediateDirectories:YES attributes:nil error:nil];
    // Peak disk: the inflated dmg (temp) + the extracted rootfs, ~2.5 GB for 10B329.
    NSNumber* freeb = nil;
    [[NSURL fileURLWithPath:parent] getResourceValue:&freeb forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:nil];
    const double need = 3.0e9;
    if (freeb && freeb.doubleValue < need) {
        LOG("Not enough free space: iOS %s needs about %.1f GB, %s has %.1f GB free.", fw->version, need / 1e9, host_name(), freeb.doubleValue / 1e9);
        return false;
    }
    ipsw::PackageOptions po;
    po.ipsw = src;
    po.pkgdir = pkg;
    po.board = fw->board;
    ipsw::parse_hex(fw->rootfs_key, &po.keys.rootfs);
    ipsw::parse_hex(fw->dt_key, &po.keys.dt_key);
    ipsw::parse_hex(fw->dt_iv, &po.keys.dt_iv);
    NSBundle* b = NSBundle.mainBundle;
    if (std::string g = guest_resource(@"OpenGLES"); !g.empty()) po.gles_override = g;
    else LOG("warning: no guest OpenGLES override in the app (GL off in the guest)");
    // GSCapabilities-<board>.plist (iPhone 5: n41ap) when bundled, else the iPhone 4 one.
    NSString* gsdev = [NSString stringWithFormat:@"GSCapabilities-%s", fw->board];
    if (!is_ios6() && os_major() != "5") {}   // iOS 5/6 data: iOS 7 boots without it
    else if (NSString* g = [b pathForResource:gsdev ofType:@"plist"] ?: [b pathForResource:@"GSCapabilities" ofType:@"plist"]) po.gscap_plist = g.UTF8String;
    // Stage weights for one progress bar: unzip (download / read) 75%, extract 23%, rest 2%.
    double t0 = now_s(), last_log = 0;
    po.progress = [&](const char* st, uint64_t d, uint64_t t) {
        double f = t ? (double)d / t : 1;
        double p = !strcmp(st, "unzip") ? 0.02 + 0.73 * f : !strcmp(st, "decrypt+extract") ? 0.75 + 0.23 * f
                 : !strcmp(st, "overlay") ? 0.98 + 0.02 * f : 0.01;
        g_build_progress = p;
        const char* what = !strcmp(st, "unzip") ? (local ? "Reading IPSW" : "Downloading") : !strcmp(st, "decrypt+extract") ? "Installing files"
                         : !strcmp(st, "overlay") ? "Finishing" : "Starting";
        std::lock_guard<std::mutex> lk(g_ui_mu);
        char buf[160];
        if (!strcmp(st, "devicetree")) snprintf(buf, sizeof buf, "%s", local ? "Opening IPSW" : "Connecting to Apple");
        else if (!strcmp(st, "unzip") && t) snprintf(buf, sizeof buf, "%s iOS %s: %.0f of %.0f MB", what, fw->version, d / 1e6, t / 1e6);
        else snprintf(buf, sizeof buf, "%s: %.0f%%", what, f * 100);
        g_ui_status = buf;
        if (now_s() - last_log > 10) { last_log = now_s(); fprintf(stderr, "[app %7.2f] rootfs build: %s\n", now_s() - g_t0, buf); }
        return true;
    };
    // Keep the screen on and ask for background time (a backgrounded download stalls, then the app is suspended).
    __block UIBackgroundTaskIdentifier bt = UIBackgroundTaskInvalid;
    dispatch_sync(dispatch_get_main_queue(), ^{
        UIApplication.sharedApplication.idleTimerDisabled = YES;
        bt = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"rootfs" expirationHandler:^{
            [UIApplication.sharedApplication endBackgroundTask:bt]; bt = UIBackgroundTaskInvalid;
        }];
    });
    g_build_progress = 0;
    g_ui_phase = UI_INSTALLING;
    LOG("Building iOS %s from %s", fw->version, src.c_str());
    ipsw::PackageResult r = ipsw::build_package(po);
    dispatch_async(dispatch_get_main_queue(), ^{
        UIApplication.sharedApplication.idleTimerDisabled = NO;
        if (bt != UIBackgroundTaskInvalid) [UIApplication.sharedApplication endBackgroundTask:bt];
    });
    if (!r.ok) { LOG("Could not get iOS %s: %s", fw->version, r.error.c_str()); return false; }
    [[NSURL fileURLWithPath:[NSString stringWithUTF8String:pkg.c_str()]] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
    g_build_progress = 1;
    LOG("iOS %s ready in %.0f s (%llu files, %.0f MB)", fw->version, now_s() - t0, (unsigned long long)r.stats.files, r.stats.bytes / 1e6);
    return true;
}

// Boot mode, after JIT (the pool is set up and the debugger detached): make sure the ipsw package exists.
// Waits for purplish_rootfs_build(); a failed build goes back to waiting (retry).
// A restore finished in this run: its first boot follows at once (no Power On tap). Any other boot waits for the tap.
static bool g_just_restored = false;
static bool ensure_rootfs(void) {   // false: the device changed while waiting (check again)
    if (!env_or("PURPLISH_ARGS", "").empty() || rootfs_pushed()) return true;
    if (ipsw::package_ready(ipsw_pkg_dir())) return true;
    LOG("iOS %s is not on %s yet.", profile_name().c_str() + 3, host_name());
    for (;;) {
        g_ui_phase = UI_NEED_ROOTFS;
        g_build_requested = false;
        // PURPLISH_AUTOSTART=1 (run.sh, scripted runs): no tap needed.
        if (env_or("PURPLISH_AUTOSTART", "0") == "1") g_build_requested = true;
        while (!g_build_requested && !g_profile_changed) usleep(100000);
        if (!g_build_requested) return false;
        g_ui_phase = UI_INSTALLING;   // at once, so the UI's poll does not flip back to the Download button
        if (build_ipsw_package()) { g_just_restored = true; return true; }
    }
}

// "Erase iPhone" (UI): the ipsw package's persistent overlay is dropped at the next boot (fresh install, Setup.app).
static std::string erase_flag(void) { return ipsw_pkg_dir() + "/.erase"; }
static std::string primed_stamp(void) { return ipsw_pkg_dir() + "/overlay.primed"; }
// First boot of a new install (no stamp, or Erase queued): it is the priming stage.
static bool needs_prime(void) {
    return !rootfs_pushed() && (access(primed_stamp().c_str(), F_OK) != 0 || access(erase_flag().c_str(), F_OK) == 0);
}

// Optional priming stage (PURPLISH_PRIME_S=<seconds>, default 0 = off: a new install boots straight to Setup.app, like a
// new iPhone). When set, a new install's first boot runs behind the startup page for that long, doing its one-time work
// (lockdownd keys, keychains, icon/LaunchServices caches, sqlite DBs) before the screen is shown at Setup.app. The
// overlay is kept either way, so later boots start primed. (No real guest reboot: ios-user restarts by re-exec,
// which would lose the JIT pool.)
static void* prime_thread(void*) {
    pthread_setname_np("prime");
    double secs = atof(env_or("PURPLISH_PRIME_S", "0").c_str()), t0 = now_s();
    while (now_s() - t0 < secs) {
        double left = secs - (now_s() - t0);
        g_build_progress = (now_s() - t0) / secs;
        {
            std::lock_guard<std::mutex> lk(g_ui_mu);
            char b[96];
            snprintf(b, sizeof b, "First boot: setting up iOS (%.0f s left)", left);
            g_ui_status = b;
        }
        usleep(500000);
    }
    close(open(primed_stamp().c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
    g_build_progress = 1;
    purplish_button(0, true); usleep(120000); purplish_button(0, false);   // wake the display (Setup.app dims it)
    g_ui_phase = UI_BOOTING;
    LOG("First boot done after %.0f s: iOS is ready", now_s() - t0);
    return nullptr;
}
// Precompiled system code (native/cpu/jit_pcache.cpp): going to the background ends a recording that has run 2+
// minutes (index sort + fsync of ~300 MB, off the main thread in background time); else it continues on return.
namespace cpu { void jit_pcache_finish(); void jit_pcache_checkpoint(double min_secs); }
static void pcache_checkpoint_background(void) {
    __block UIBackgroundTaskIdentifier bt = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"pcache" expirationHandler:^{
        [UIApplication.sharedApplication endBackgroundTask:bt]; bt = UIBackgroundTaskInvalid;
    }];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        cpu::jit_pcache_checkpoint(120);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (bt != UIBackgroundTaskInvalid) { [UIApplication.sharedApplication endBackgroundTask:bt]; bt = UIBackgroundTaskInvalid; }
        });
    });
}

// Erase iPhone (UI). Never boots iOS: the device is left off, and starting it shows Setup. Leaves the flag, which the
// next boot's setup turns into a fresh overlay (prepare_package at the app's first boot, erase_overlay_now() in
// ios_user_reboot_hook for later boots). iOS running: it is powered off now (no app restart) and erased while off.
// Returns 1 = iOS is being powered off, 0 = it was not running (erased now if off, else at the next start).
static std::string g_boot_pkg, g_boot_ov;
static std::mutex g_erase_mu;
extern "C" bool ios_user_request_reboot(int howto);   // native/main.cpp (--on-reboot warm)
static void erase_overlay_now(void);
static void jailbreak_overlay_now(void);
static void safemode_overlay_now(void);
extern "C" int purplish_erase_ios(void) {
    close(open(erase_flag().c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
    int ph = g_ui_phase.load();
    if (rootfs_pushed() || g_boot_ov.empty()) { LOG("iPhone will be erased at the next start"); return 0; }
    if (ph == UI_OFF) { erase_overlay_now(); return 0; }
    if ((ph == UI_BOOTING || ph == UI_PRIMING) && ios_user_request_reboot(8)) {   // RB_HALT: off, erased in the hook
        LOG("Erase iPhone: powering iOS off");
        return 1;
    }
    LOG("iPhone will be erased at the next start");
    return 0;
}

// Menu > Shut Down / Force Shut Down (UI), iOS running only. Shut Down: iOS shuts down as launchd does it (every
// job gets SIGTERM and exits), then powers off (native/main.cpp ios_user_request_shutdown). Force: the host ends
// every task at once, as Erase does. Either way the startup page comes back. 1 = asked, 0 = not running.
extern "C" bool ios_user_request_shutdown(void);   // native/main.cpp
extern "C" int purplish_shut_down(bool force) {
    if (g_ui_phase.load() != UI_BOOTING) return 0;
    if (force ? ios_user_request_reboot(8) : ios_user_request_shutdown()) {
        LOG(force ? "Force Shut Down: powering iOS off now" : "Shut Down: asking iOS to shut down");
        return 1;
    }
    return 0;
}

// Erase Device (UI): deletes the downloaded iOS package (rootfs + overlay), so the device asks to download it again.
// Running: iOS is powered off first (the reboot hook wipes it). Off, ready or waiting: wiped now. Not while installing.
static std::atomic<bool> g_wipe_rootfs{false};

// ---- Precompiled system code (native/cpu/jit_pcache.cpp), Settings > JIT (default) and device section ----
namespace cpu { bool jit_pcache_recording(); void jit_pcache_discard(); }
static const bool g_pcache_user_env = getenv("IOSUSER_JIT_PCACHE") != nullptr;   // set by hand: left alone
static std::atomic<int> g_pcache_on{-1};   // -1 = from purplish.env at launch
static bool pcache_enabled() {
    int v = g_pcache_on.load();
    return v >= 0 ? v != 0 : env_or("PURPLISH_PCACHE", "0") != "0";
}
static int os_major_num() { return atoi(os_major().c_str()); }
// Applies at the next iOS start (the UI also saves it to purplish.env for later launches).
extern "C" void purplish_pcache_set_enabled(bool on) { g_pcache_on = on ? 1 : 0; LOG("Precompiled system code: %s from the next start", on ? "on" : "off"); }
// Bytes on disk for the current device's package (the finished file, or the recording so far); state: 0 none,
// 1 ready, 2 recording now.
extern "C" int64_t purplish_pcache_info(int* state) {
    struct stat st{};
    const std::string pc = ipsw_pkg_dir() + "/jit.pcache";
    if (cpu::jit_pcache_recording() && stat((pc + ".tmp").c_str(), &st) == 0) { *state = 2; return st.st_size; }
    if (stat(pc.c_str(), &st) == 0) { *state = 1; return st.st_size; }
    *state = 0;
    return 0;
}
// Deletes it; a recording in progress stops. The next start records it again (if on).
extern "C" void purplish_pcache_reset(void) {
    if (g_boot_pkg == ipsw_pkg_dir()) cpu::jit_pcache_discard();
    const std::string pc = ipsw_pkg_dir() + "/jit.pcache";
    unlink(pc.c_str());
    unlink((pc + ".tmp").c_str());
    LOG("Precompiled system code deleted; the next start records it again");
}
static void wipe_rootfs_now(void);
extern "C" int purplish_erase_device(void) {
    int ph = g_ui_phase.load();
    if (rootfs_pushed() || !env_or("PURPLISH_ARGS", "").empty()) return 0;
    if (ph == UI_INSTALLING || ph == UI_PRIMING || ph == UI_NEED_ROOTFS) return 0;
    if (ph == UI_BOOTING) {
        g_wipe_rootfs = true;
        if (ios_user_request_reboot(8)) { LOG("Erase Device: powering iOS off"); return 1; }
        g_wipe_rootfs = false;
        return 0;
    }
    wipe_rootfs_now();
    return 0;
}

// ---- IPA installs (apprt/ios/guest) ----
// The guest installs them itself, with installd, like a real phone: the app seeds the overlay with
// /usr/local/bin/appinstalld (inbox watcher) and wraps /usr/sbin/syslogd to start it at boot. IPAs picked in the UI
// (or opened in Purplish) wait in Library/Application Support/purplish/ipa-queue until iOS has an overlay, then move
// to the overlay's inbox (same volume: rename). The watcher writes Media/Purplish/status (see appinstalld.c).
static std::mutex g_ipa_mu;
static std::string g_overlay;   // set once the boot overlay is ready (ipsw: kept across launches, so installs stay)
static const char* const kIpaMedia = "/private/var/mobile/Media/Purplish";
static std::string ipa_queue_dir(void) { return std::string(NSHomeDirectory().UTF8String) + "/Library/Application Support/purplish/ipa-queue"; }

// Seeds appinstalld + the syslogd wrapper into the overlay (every boot: kept overlays made before this feature
// get it too, and app updates refresh the helper). Clears the last run's pid and status files.
// App compat (apprt/ios/guest/appcompat.c): per-app fixes for app bugs that would break them on a real iOS 6 device
// too. Seeded to /usr/lib/purplish/appcompat.dylib every boot and inserted into user apps through the kernel's
// IOSUSER_EXEC_ENV (appended to any value from purplish.env). Each fix checks for its exact binary first.
// The insert rule is process-wide env: set or cleared on every boot. A rule left from an iOS 6 boot made every app
// of a later boot in the same process (device switch, e.g. to iOS 3.1.3) die in dyld: "could not load inserted library".
static void set_app_compat_env(bool on) {
    static const std::string rule = "/mobile/Applications/:DYLD_INSERT_LIBRARIES=/usr/lib/purplish/appcompat.dylib";
    const char* cur = getenv("IOSUSER_EXEC_ENV");
    std::string v;
    for (std::string s = cur ? cur : ""; !s.empty();) {
        size_t semi = s.find(';');
        std::string part = s.substr(0, semi);
        if (!part.empty() && part != rule) v += (v.empty() ? "" : ";") + part;
        s = semi == std::string::npos ? "" : s.substr(semi + 1);
    }
    if (on) v += (v.empty() ? "" : ";") + rule;
    if (v.empty()) unsetenv("IOSUSER_EXEC_ENV");
    else setenv("IOSUSER_EXEC_ENV", v.c_str(), 1);
}
static void seed_app_compat(const std::string& ov) {
    std::string dylib = guest_resource(@"appcompat");
    if (dylib.empty()) { LOG("no appcompat.dylib in this build (apprt/ios/guest not built): app fixes are off"); return; }
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(ov + "/usr/lib/purplish", ec);
    if (!fs::copy_file(dylib, ov + "/usr/lib/purplish/appcompat.dylib", fs::copy_options::overwrite_existing, ec)) {
        LOG("appcompat: seed failed (%s)", ec.message().c_str());
        return;
    }
    set_app_compat_env(true);
}

static void seed_greenish_ui(const std::string& ov) {
    std::string dylib = guest_resource(@"greenish_ui");
    if (dylib.empty()) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(ov + "/usr/lib/greenish", ec);
    if (fs::copy_file(dylib, ov + "/usr/lib/greenish/greenish_ui.dylib", fs::copy_options::overwrite_existing, ec)) {
        chmod((ov + "/usr/lib/greenish/greenish_ui.dylib").c_str(), 0755);
    }
}

static bool seed_app_installer(const std::string& pkg, const std::string& ov) {
    // App installs (appinstalld + the App Store path) are tested on iOS 3, 4, 5 and 6; other versions boot without them.
    // The per-app fixes (appcompat.dylib) are iOS 6 only.
    set_app_compat_env(false);   // seed_app_compat turns it back on (iOS 6)
    std::string om = os_major();
    if (om == "8") seed_greenish_ui(ov);
    if (om != "2" && om != "3" && om != "4" && om != "5" && !is_ios6() && om != "8") { LOG("iOS %s: app installs and app fixes are off", om.c_str()); return false; }
    if (is_ios6()) seed_app_compat(ov);
    // iPhone OS 1/2 (armv6): the armv6 builds (armv6fix.py).
    bool v6 = om == "1" || om == "2";
    std::string inst = guest_resource(v6 ? @"appinstalld-armv6" : @"appinstalld"), wrap = guest_resource(v6 ? @"syslogd-wrap-armv6" : @"syslogd-wrap");
    if (inst.empty() || wrap.empty()) { LOG("no IPA installer in this build (apprt/ios/guest not built): app installs are off"); return false; }
    std::string real = ov + "/usr/sbin/syslogd.real", rootsl = pkg + "/rootfs/usr/sbin/syslogd";
    std::error_code ec;
    namespace fs = std::filesystem;
    fs::create_directories(ov + "/usr/sbin", ec);
    fs::create_directories(ov + "/usr/local/bin", ec);
    if (access(real.c_str(), F_OK) != 0 && !fs::copy_file(rootsl, real, ec)) {
        LOG("IPA installer: cannot copy %s (%s)", rootsl.c_str(), ec.message().c_str());
        return false;
    }
    bool ok = fs::copy_file(inst, ov + "/usr/local/bin/appinstalld", fs::copy_options::overwrite_existing, ec) &&
              fs::copy_file(wrap, ov + "/usr/sbin/syslogd", fs::copy_options::overwrite_existing, ec);
    if (!ok) { LOG("IPA installer: seed failed (%s)", ec.message().c_str()); return false; }
    for (auto p : {real, ov + "/usr/local/bin/appinstalld", ov + "/usr/sbin/syslogd"}) chmod(p.c_str(), 0755);
    std::string m = ov + kIpaMedia;
    fs::create_directories(m + "/inbox", ec);
    unlink((m + "/appinstalld.pid").c_str());
    unlink((m + "/status").c_str());
    // App Store-style installs (placeholder icon + progress): appinstalld reads the server's URL from here.
    fs::create_directories(m + "/work", ec);
    std::string url = ipa_server_start(m + "/work");
    // The stock App Store (store_server.h): installable apps are the IPAs in this folder (Files > Purplish > Store).
    std::string store_dir = std::string(NSHomeDirectory().UTF8String) + "/Documents/Store";
    fs::create_directories(store_dir, ec);
    store_set_ipa_dir(store_dir);
    if (NSString* cat = [[NSBundle mainBundle] pathForResource:@"catalog" ofType:@"db"]) store_set_bundled_db(cat.UTF8String);
    store_set_os(profile_name());
    store_set_home([] { purplish_button(0, true); usleep(120000); purplish_button(0, false); });
    if (url.empty()) unlink((m + "/server").c_str());
    else if (FILE* f = fopen((m + "/server").c_str(), "w")) { fprintf(f, "%s\n", url.c_str()); fclose(f); }
    ipa_server_seed_prefs(ov, url);
    ipa_server_seed_internal_build(ov, pkg + "/rootfs");
    return true;
}

// One app install at a time, and only while iOS runs: nothing queues. Any IPA left over from an earlier run (the
// host queue, the overlay's inbox or the watcher's work dir) is dropped at boot, so a boot never starts a pile of
// installs. Caller holds g_ipa_mu.
static void drop_ipa_leftovers_locked(const std::string& ov) {
    std::error_code ec;
    namespace fs = std::filesystem;
    std::vector<std::string> dirs = {ipa_queue_dir()};
    if (!ov.empty()) { dirs.push_back(ov + kIpaMedia + "/inbox"); dirs.push_back(ov + kIpaMedia + "/work"); }
    for (const std::string& d : dirs) {
        std::vector<fs::path> gone;
        for (auto it = fs::directory_iterator(d, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
            if (it->path().extension() == ".ipa" || it->path().extension() == ".part") gone.push_back(it->path());
        ec.clear();
        for (const fs::path& f : gone) { LOG("IPA %s: dropped (left over from an earlier run)", f.filename().c_str()); fs::remove(f, ec); }
    }
}

// An install is in progress: an IPA handed to iOS that the watcher has not finished (inbox or work dir), or its
// status line says installing. Caller holds g_ipa_mu.
static bool ipa_busy_locked(void) {
    if (g_overlay.empty()) return false;
    std::error_code ec;
    namespace fs = std::filesystem;
    for (const char* sub : {"/inbox", "/work"}) {
        for (auto it = fs::directory_iterator(g_overlay + kIpaMedia + sub, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::string f = it->path().filename().string();
            if (it->path().extension() == ".part" || (it->path().extension() == ".ipa" && !(f.size() > 5 && f.compare(0, 5, ".try-") == 0)))
                return true;
        }
        ec.clear();
    }
    char st[32] = "";
    if (FILE* f = fopen((g_overlay + kIpaMedia + "/status").c_str(), "r")) { if (!fgets(st, sizeof st, f)) st[0] = 0; fclose(f); }
    return strncmp(st, "installing", 10) == 0;
}

// UI: hand the IPA at path (a copy the app made; it is moved or deleted) straight to the running iOS. Refused (false)
// while iOS is not running or another install is in progress: the UI only offers Install App when neither holds.
// Why the last purplish_install_ipa said no, for the UI (empty: it did not, or no reason to give).
static std::string g_install_refusal;
extern "C" bool purplish_install_refusal(char* buf, size_t n) {
    std::lock_guard<std::mutex> lk(g_ipa_mu);
    snprintf(buf, n, "%s", g_install_refusal.c_str());
    return !g_install_refusal.empty();
}

extern "C" bool purplish_install_ipa(const char* path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::lock_guard<std::mutex> lk(g_ipa_mu);
    fs::path src(path);
    g_install_refusal.clear();
    if (g_overlay.empty() || ipa_busy_locked()) {
        LOG("IPA %s: refused (%s)", src.filename().c_str(), g_overlay.empty() ? "iOS is not running" : "another app is installing");
        g_install_refusal = g_overlay.empty() ? "Start iOS first." : "Another app is installing. Try again when it is done.";
        fs::remove(src, ec);
        return false;
    }
    // MinimumOSVersion above this iOS: refuse here, before iOS starts an install it would only fail.
    const ipsw::Firmware* fw = ipsw::known_firmware(profile_name());
    if (std::string why = ipa_check_min_os(path, fw ? fw->version : ""); !why.empty()) {
        LOG("IPA %s: refused (%s)", src.filename().c_str(), why.c_str());
        g_install_refusal = why;
        fs::remove(src, ec);
        return false;
    }
    std::string inbox = g_overlay + kIpaMedia + "/inbox";
    fs::create_directories(inbox, ec);
    std::string n = src.stem().string() + ".ipa", part = inbox + "/." + n + ".part", dst = inbox + "/" + n;
    if (rename(path, part.c_str()) != 0 && !(fs::copy_file(src, part, fs::copy_options::overwrite_existing, ec) && (fs::remove(src, ec), true))) {
        LOG("IPA %s: %s", src.filename().c_str(), strerror(errno));
        fs::remove(src, ec);
        return false;
    }
    if (rename(part.c_str(), dst.c_str()) != 0) { LOG("IPA %s: %s", n.c_str(), strerror(errno)); fs::remove(part, ec); return false; }
    LOG("IPA handed to iOS: %s", n.c_str());
    return true;
}

// UI poll: number of IPAs waiting (queue + inbox, not the one installing); buf = the watcher's status line
// ("<state>\t<percent>\t<file>\t<detail>", empty before iOS has started it).
extern "C" int purplish_install_poll(char* buf, size_t n) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::lock_guard<std::mutex> lk(g_ipa_mu);
    buf[0] = 0;
    int waiting = 0;
    auto count = [&](const std::string& d) {
        for (auto it = fs::directory_iterator(d, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            std::string f = it->path().filename().string();
            if (!f.empty() && f[0] != '.' && it->path().extension() == ".ipa") waiting++;
        }
        ec.clear();
    };
    count(ipa_queue_dir());
    if (!g_overlay.empty()) {
        count(g_overlay + kIpaMedia + "/inbox");
        if (FILE* f = fopen((g_overlay + kIpaMedia + "/status").c_str(), "r")) {
            if (fgets(buf, (int)n, f)) buf[strcspn(buf, "\n")] = 0;
            fclose(f);
        }
    }
    return waiting;
}

// Leftovers of the previous run in a kept overlay, as mkoverlay.sh cleans them: daemon sockets and pid files
// (a guest killed with the app never removes them).
// Deletes an overlay tree the guest wrote: read-only folders and chflags (uchg) made NSFileManager stop half way,
// leaving a partial overlay that prepare_package then kept (no System/: no GL override). Returns true when gone.
static bool remove_tree(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(path, ec))) return true;
    lchflags(path.c_str(), 0);
    chmod(path.c_str(), 0755);
    for (auto it = fs::recursive_directory_iterator(path, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const std::string q = it->path().string();
        lchflags(q.c_str(), 0);
        if (it->is_directory(ec) && !it->is_symlink(ec)) chmod(q.c_str(), 0755);
    }
    ec.clear();
    fs::remove_all(path, ec);
    if (ec || fs::exists(fs::symlink_status(path, ec))) {
        // Last resort: move it aside so a fresh copy can take its place.
        std::string aside = path + ".old-" + std::to_string((long)time(nullptr));
        if (rename(path.c_str(), aside.c_str()) == 0) { LOG("overlay: could not delete all of it; moved aside"); return true; }
        LOG("overlay: delete failed: %s", ec.message().c_str());
        return false;
    }
    return true;
}

static void clean_overlay(const std::string& ov) {
    std::error_code ec;
    namespace fs = std::filesystem;
    std::vector<fs::path> drop;
    for (auto it = fs::recursive_directory_iterator(ov + "/private/var", fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        auto s = it->symlink_status(ec);
        if (s.type() == fs::file_type::socket) drop.push_back(it->path());
    }
    for (auto it = fs::directory_iterator(ov + "/private/var/run", ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        if (it->path().extension() == ".pid") drop.push_back(it->path());
    for (auto& p : drop) fs::remove(p, ec);
    if (!drop.empty()) LOG("overlay: removed %zu stale sockets/pid files", drop.size());
}

// Boot mode package and the overlay to boot with (ov).
//  ipsw:   ios6-ipsw, built by ensure_rootfs (real symlinks: no fixup). The overlay (ios6-ipsw/overlay) is the
//          phone's /var etc. and is KEPT across launches like a real iPhone: the first boot runs Setup.app and the
//          first-boot work (keys, caches, databases) once; later boots start primed. Made from overlay-base when
//          missing or after Erase iPhone.
//  pushed: <container>/Library/Application Support/purplish/ios6 (PURPLISH_PKG overrides, container-relative):
//          recreate the symlinks devicectl could not copy (once per push: SYMLINKS.tsv newer than the stamp),
//          check it, exclude the tree from backup.
static bool prepare_package(std::string& pkg, std::string& ovp) {
    NSFileManager* fm = [NSFileManager defaultManager];
    if (!rootfs_pushed()) {
        pkg = ipsw_pkg_dir();
        if (!ipsw::package_ready(pkg)) { LOG("iOS package missing at %s", pkg.c_str()); return false; }
    } else {
        pkg = std::string(NSHomeDirectory().UTF8String) + "/" + env_or("PURPLISH_PKG", "Library/Application Support/purplish/ios6");
        struct stat st_sym, st_stamp;
        if (stat((pkg + "/SYMLINKS.tsv").c_str(), &st_sym) != 0) { LOG("No pushed iOS 6 package on this iPhone. Plug it into the Mac and run apprt/ios/run.sh (STIK=1), or turn off Pushed Package. [%s]", pkg.c_str()); return false; }
        std::string stamp = pkg + "/.fixup-done";
        double t = now_s();
        if (stat(stamp.c_str(), &st_stamp) != 0 || st_stamp.st_mtime < st_sym.st_mtime || getenv("PURPLISH_FIXUP")) {
            int bad = purplish_pkg_fixup(pkg.c_str(), stderr);
            LOG("pkg fixup: %d problems in %.1f s", bad, now_s() - t);
            if (bad == 0) close(open(stamp.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
            t = now_s();
            int cbad = purplish_pkg_check(pkg.c_str(), 2000, stderr);
            LOG("pkg check: %d problems in %.1f s", cbad, now_s() - t);
            [[NSURL fileURLWithPath:[NSString stringWithUTF8String:pkg.c_str()]] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
        }
    }
    NSString* P = [NSString stringWithUTF8String:pkg.c_str()];
    NSError* err = nil;
    double t = now_s();
    if (!rootfs_pushed()) {
        ovp = pkg + "/overlay";
        NSString* ov = [NSString stringWithUTF8String:ovp.c_str()];
        if (access(erase_flag().c_str(), F_OK) == 0) {
            remove_tree(ovp);
            unlink(primed_stamp().c_str());
            unlink(erase_flag().c_str());
            LOG("erased: fresh iOS install");
        }
        const std::string rel = "/System/Library/Frameworks/OpenGLES.framework/OpenGLES";
        // A package built by an older app keeps that app's GL override (e.g. armv7 only, so arm64 SpringBoard on the
        // 5S gets the cached OpenGLES and dies in libRIP with no context): bring overlay-base and overlay up to the
        // app's copy. Only where the override is already there (its absence is how a package has GL off).
        if (std::string g = guest_resource(@"OpenGLES"); !g.empty()) {
            for (const std::string& b : {pkg + "/overlay-base" + rel, ovp + rel}) {
                if (access(b.c_str(), F_OK) != 0 || same_file_bytes(g, b)) continue;
                std::error_code ec;
                std::filesystem::copy_file(g, b, std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) LOG("overlay: GL override update failed (%s): %s", b.c_str(), ec.message().c_str());
                else { ::chmod(b.c_str(), 0755); LOG("overlay: GL override updated from the app (%s)", b.c_str()); }
            }
        }
        if ([fm fileExistsAtPath:ov]) {
            clean_overlay(ovp);
            // A half-erased overlay (older builds) lost the GL override: put it back from overlay-base.
            const std::string bin = ovp + rel, src = pkg + "/overlay-base" + rel;
            std::error_code ec;
            if (access(bin.c_str(), F_OK) != 0 && access(src.c_str(), R_OK) == 0) {
                std::filesystem::create_directories(std::filesystem::path(bin).parent_path(), ec);
                if (std::filesystem::copy_file(src, bin, ec)) LOG("overlay: GL override restored");
            }
            std::string oerr;
            if (!ipsw::launchd_overrides(pkg + "/rootfs", ovp, &oerr)) LOG("overlay: %s", oerr.c_str());
            return true;
        }
        unlink(primed_stamp().c_str());
        if (![fm copyItemAtPath:[P stringByAppendingPathComponent:@"overlay-base"] toPath:ov error:&err]) {
            LOG("overlay copy failed: %s", err.localizedDescription.UTF8String);
            return false;
        }
        LOG("new iPhone overlay in %.1f s (first boot: Setup.app)", now_s() - t);
        std::string oerr;   // packages built before launchd_overrides existed
        if (!ipsw::launchd_overrides(pkg + "/rootfs", ovp, &oerr)) LOG("overlay: %s", oerr.c_str());
        return true;
    }
    ovp = pkg + "/ov-run";
    NSString* ov = [NSString stringWithUTF8String:ovp.c_str()];
    [fm removeItemAtPath:ov error:nil];
    if (![fm copyItemAtPath:[P stringByAppendingPathComponent:@"overlay-base"] toPath:ov error:&err]) {
        LOG("overlay copy failed: %s", err.localizedDescription.UTF8String);
        return false;
    }
    LOG("fresh overlay in %.1f s", now_s() - t);
    return true;
}

// PURPLISH_GLPROBE: the GL host's self-test (22 checks: ES 2.0 frame into IOSurface-like guest memory, the
// EAGL drawable present from a second thread, an ES1 context) on this plain pthread, PNGs to Documents/glprobe/.
static void gl_probe(int mode) {
#ifdef PURPLISH_HAVE_GLES_SELFTEST
    std::string dir = g_docs + "/glprobe";
    mkdir(dir.c_str(), 0755);
    gles_selftest_info info;
    double t = now_s();
    gles_selftest(stderr, dir.c_str(), &info);
    LOG("GLPROBE: %d/%d pass, renderer=%s, version=%s; ES1 renderer=%s, version=%s (%.0f ms)", info.pass, info.total,
        info.renderer, info.version, info.renderer_es1, info.version_es1, (now_s() - t) * 1e3);
#else
    LOG("GLPROBE: not built (no ${EMU_BUILD}/gles/libgles_selftest.a when the app was configured)");
#endif
    if (mode == 1) {
        LOG("GLPROBE: exiting (PURPLISH_GLPROBE=2 carries on to the emulator)");
        fflush(stderr);
        _exit(0);
    }
}

// PURPLISH_PERF: tail of each [perf] line, on the perf writer thread once a second: process CPU % (sum of
// per-thread CPU over the last interval, one core = 100%), thermal state, top 5 threads by CPU (host thread
// names: guest threads are <pid>.<exe>.<tid>, see native/kern/kernel.cpp).
static const char* thermal_name(NSProcessInfoThermalState s) {
    switch (s) {
        case NSProcessInfoThermalStateNominal: return "nominal";
        case NSProcessInfoThermalStateFair: return "fair";
        case NSProcessInfoThermalStateSerious: return "serious";
        case NSProcessInfoThermalStateCritical: return "critical";
    }
    return "?";
}

static void perf_line_extra(char* buf, size_t n) {
    static std::unordered_map<uint64_t, uint64_t> prev;   // thread id -> cpu ns
    static double prev_t = 0;
    double t = now_s();
    thread_act_array_t th = nullptr;
    mach_msg_type_number_t cnt = 0;
    struct Row { uint64_t d; char name[64]; };
    std::vector<Row> rows;
    std::unordered_map<uint64_t, uint64_t> cur;
    uint64_t total = 0;
    if (task_threads(mach_task_self(), &th, &cnt) == KERN_SUCCESS) {
        for (mach_msg_type_number_t i = 0; i < cnt; i++) {
            thread_identifier_info_data_t idi;
            mach_msg_type_number_t c1 = THREAD_IDENTIFIER_INFO_COUNT;
            thread_extended_info_data_t ei;
            mach_msg_type_number_t c2 = THREAD_EXTENDED_INFO_COUNT;
            if (thread_info(th[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&idi, &c1) == KERN_SUCCESS &&
                thread_info(th[i], THREAD_EXTENDED_INFO, (thread_info_t)&ei, &c2) == KERN_SUCCESS) {
                uint64_t ns = ei.pth_user_time + ei.pth_system_time;
                cur[idi.thread_id] = ns;
                auto it = prev.find(idi.thread_id);
                uint64_t d = prev_t > 0 ? (it != prev.end() && ns >= it->second ? ns - it->second : (it == prev.end() ? ns : 0)) : 0;
                total += d;
                Row r{d, {}};
                strlcpy(r.name, ei.pth_name[0] ? ei.pth_name : "?", sizeof r.name);
                for (char* p = r.name; *p; p++) if (*p == ' ' || *p == ',' || *p == ':') *p = '_';
                rows.push_back(r);
            }
            mach_port_deallocate(mach_task_self(), th[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)th, cnt * sizeof(thread_act_t));
    }
    double dt = prev_t > 0 ? t - prev_t : 0;
    prev.swap(cur);
    prev_t = t;
    size_t k = std::min<size_t>(5, rows.size());
    std::partial_sort(rows.begin(), rows.begin() + k, rows.end(), [](const Row& a, const Row& b) { return a.d > b.d; });
    int o = snprintf(buf, n, "cpu=%.0f%% threads=%u thermal=%s top=", dt > 0 ? total / 1e7 / dt : 0.0, cnt,
                     thermal_name(NSProcessInfo.processInfo.thermalState));
    for (size_t i = 0; i < k && o > 0 && (size_t)o < n; i++)
        o += snprintf(buf + o, n - o, "%s%s:%.0f", i ? "," : "", rows[i].name, dt > 0 ? rows[i].d / 1e7 / dt : 0.0);
}

static void perf_note_qos(const char* who) {
    if (!perf::on) return;
    const char* q;
    switch (qos_class_self()) {
        case QOS_CLASS_USER_INTERACTIVE: q = "user-interactive"; break;
        case QOS_CLASS_USER_INITIATED: q = "user-initiated"; break;
        case QOS_CLASS_DEFAULT: q = "default"; break;
        case QOS_CLASS_UTILITY: q = "utility"; break;
        case QOS_CLASS_BACKGROUND: q = "background"; break;
        default: q = "unspecified"; break;
    }
    char b[128];
    snprintf(b, sizeof b, "[perf-qos] %s thread: %s", who, q);
    perf::note(b);
}

// Ask StikDebug to attach to this pid (StikJIT INTEGRATION.md: stikdebug://enable-jit, attach by pid,
// universal.js speaks the brk #0xf00d protocol dual_map.cpp uses). Also the UI's "Open StikDebug" button.
extern "C" void purplish_open_jit_helper(void) {
    NSString* u = [NSString stringWithFormat:@"stikdebug://enable-jit?bundle-id=%@&pid=%d&script-name=universal.js",
                   NSBundle.mainBundle.bundleIdentifier, getpid()];
    dispatch_async(dispatch_get_main_queue(), ^{
        [UIApplication.sharedApplication openURL:[NSURL URLWithString:u] options:@{} completionHandler:^(BOOL ok) {
            LOG(ok ? "StikDebug opened; waiting for it to attach" : "could not open StikDebug (installed?): enable JIT for Purplish there by hand");
        }];
    });
}

// Built-in StikJIT (BuiltInJIT.swift starts PlugIns/PurplishJIT.appex, which attaches like StikDebug does). The
// JIT wait needs no result: it sees CS_DEBUGGED; a failure is for the UI (BuiltInJIT.lastFailed) and run.log.
extern "C" int purplish_builtin_jit_start(void);   // BuiltInJIT.swift: 0 started, 1 use StikDebug, 2 ask the user
extern "C" void purplish_builtin_jit_log(const char* msg) { LOG("built-in JIT: %s", msg); }
extern "C" void purplish_builtin_jit_done(bool ok, const char* msg) { LOG("built-in JIT %s: %s", ok ? "done" : "FAILED", msg); }

// Another device picked while iOS is off: this run's iOS is gone (every task ended, guest memory freed), so a fresh
// run for the new device starts on its own thread from boot_thread() (its package, Restore iOS if missing, then
// Power On), and this thread, the old run's last one, stays parked. The JIT pool and the screen view carry over.
static void* boot_thread(void*);
[[noreturn]] static void switch_device(void) {
    LOG("Switching to %s", profile_name().c_str());
    {
        std::lock_guard<std::mutex> lk(g_ipa_mu);
        g_overlay.clear();   // IPAs wait for the new device's boot
    }
    g_boot_pkg.clear(); g_boot_ov.clear();
    g_start_picked = false;
    g_switched = true;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INITIATED, 0);
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_t th;
    pthread_create(&th, &at, boot_thread, nullptr);
    pthread_attr_destroy(&at);
    for (;;) pause();
}

// ---- Power off / restart without leaving the app (ios-user --on-reboot warm) ----
// iOS shut down (launchd's reboot()), every guest task has ended; the JIT pool, display and GL host stay. Restart
// (RB_AUTOBOOT) boots again at once; power off (RB_HALT) shows the startup page until the device is picked again.
// Between the boots: what the app does before a boot (stale sockets/pids, the IPA helper and its pid file: guest pids
// start low again, and a stale appinstalld.pid could name a live process of the new boot).
extern "C" void purplish_frame_unlit(void);   // native/host/display_ios.mm
extern "C" int ios_user_reboot_hook(int howto) {
    bool halt = (howto & 8) != 0;
    cpu::jit_pcache_finish();   // a recording of precompiled system code is kept (index written) when iOS goes down
    LOG(halt ? "iOS is off" : "iOS is restarting");
    footprint_line(halt ? "ios-off" : "ios-restart");
    purplish_frame_unlit();   // boot logo again until iOS draws
    erase_overlay_now();      // Erase iPhone powered iOS off: wipe now, while off (also if erased while off: purplish_erase_ios)
    if (halt) {
        g_start_picked = false;
        unfix_profile();   // off: the UI may pick another device
        if (g_wipe_rootfs.exchange(false)) wipe_rootfs_now();   // Erase Device: the loop below restarts the run, asking for iOS again
        g_ui_phase = UI_OFF;
        for (;;) {
            while (!g_start_picked && !g_profile_changed) usleep(50000);
            if (g_profile_changed) switch_device();
            if (fix_profile()) break;
        }
        LOG("Starting iOS again");
    }
    erase_overlay_now();
    jailbreak_overlay_now();   // Settings > Jailbreak restarted iOS for it (or it was set while off)
    safemode_overlay_now();
    if (!g_boot_ov.empty()) {
        clean_overlay(g_boot_ov);
        if (seed_app_installer(g_boot_pkg, g_boot_ov)) {
            std::lock_guard<std::mutex> lk(g_ipa_mu);
            g_overlay = g_boot_ov;
            drop_ipa_leftovers_locked(g_overlay);
        }
    }
    g_ui_phase = UI_BOOTING;
    return 1;
}

// iOS is down (off, ready, or never started): delete this device's package and make the pre-boot loops check again.
static void wipe_rootfs_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    { std::lock_guard<std::mutex> lk(g_ipa_mu); g_overlay.clear(); }
    remove_tree(ipsw_pkg_dir());
    LOG("Erase Device: iOS %s deleted from %s", profile_name().c_str(), host_name());
    g_profile_changed = true;
}

// Erase flag set, iOS down: fresh overlay from overlay-base (native/main.cpp re-seeds its host files and whiteouts
// before the next boot). No-op without the flag.
static void erase_overlay_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    if (!g_boot_ov.empty() && !rootfs_pushed() && access(erase_flag().c_str(), F_OK) == 0) {
        double t = now_s();
        { std::lock_guard<std::mutex> lk(g_ipa_mu); g_overlay.clear(); }   // IPAs queue on the host meanwhile
        NSFileManager* fm = [NSFileManager defaultManager];
        NSString* ov = [NSString stringWithUTF8String:g_boot_ov.c_str()];
        NSString* base = [[NSString stringWithUTF8String:g_boot_pkg.c_str()] stringByAppendingPathComponent:@"overlay-base"];
        remove_tree(g_boot_ov);
        NSError* err = nil;
        if (![fm copyItemAtPath:base toPath:ov error:&err]) {
            LOG("erase: overlay copy failed: %s", err.localizedDescription.UTF8String);
            mkdir(g_boot_ov.c_str(), 0755);
        }
        unlink(erase_flag().c_str());
        close(open(primed_stamp().c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
        LOG("erased in %.1f s: fresh iOS install (Setup.app)", now_s() - t);
    }
}

// ---- Jailbreak (Settings > Jailbreak; native/ipsw/jailbreak.cpp) ----
// The Cydia bootstrap is downloaded once (SHA-256 checked) to App Support/purplish/cydia-bootstrap.tar.gz
// (PURPLISH_BOOTSTRAP=<url or path> overrides the source), then unpacked into the phone's overlay while iOS is down,
// like Erase (flag .jailbreak): now if iOS is off, else iOS restarts for it, else at the next start. Erase iPhone
// drops the overlay, so it also undoes the jailbreak. The syslogd wrapper runs Cydia's boot job (apprt/ios/guest).
enum { JB_FAILED = -1, JB_NONE = 0, JB_DOWNLOADING = 1, JB_PENDING = 2, JB_INSTALLING = 3, JB_DONE = 4 };
static std::atomic<int> g_jb_state{JB_NONE};
static std::atomic<double> g_jb_progress{0};
static std::mutex g_jb_mu;
static std::string g_jb_error;   // g_jb_mu
static std::string jailbreak_flag(void) { return ipsw_pkg_dir() + "/.jailbreak"; }
static std::string bootstrap_path(void) { return std::string(NSHomeDirectory().UTF8String) + "/Library/Application Support/purplish/cydia-bootstrap.tar.gz"; }
static void jb_fail(const std::string& e) {
    { std::lock_guard<std::mutex> lk(g_jb_mu); g_jb_error = e; }
    g_jb_state = JB_FAILED;
    LOG("Jailbreak failed: %s", e.c_str());
}

// Flag set, iOS down: unpack into the boot overlay. After erase_overlay_now() (an erase queued with it wins first).
static void jailbreak_overlay_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    if (!g_boot_ov.empty() && !rootfs_pushed()) ipsw::repair_setuid_marks(bootstrap_path(), g_boot_ov);
    if (g_boot_ov.empty() || rootfs_pushed() || access(jailbreak_flag().c_str(), F_OK) != 0) return;
    g_jb_state = JB_INSTALLING;
    double t = now_s();
    ipsw::JailbreakOptions o;
    o.tarball = bootstrap_path(); o.rootfs = g_boot_pkg + "/rootfs"; o.overlay = g_boot_ov;
    o.progress = [](uint64_t d, uint64_t n) { g_jb_progress = n ? (double)d / n : 0; };
    auto r = ipsw::install_bootstrap(o);
    unlink(jailbreak_flag().c_str());
    if (!r.ok) { jb_fail(r.error); return; }
    g_jb_state = JB_DONE;
    LOG("Jailbroken in %.1f s: %llu files, %llu dirs, %llu symlinks (%llu skipped)", now_s() - t, (unsigned long long)r.files,
        (unsigned long long)r.dirs, (unsigned long long)r.symlinks, (unsigned long long)r.skipped);
}

extern "C" void greenish_trigger_control_center(void) {
    if (g_boot_ov.empty()) return;
    std::string dir = g_boot_ov + "/private/tmp";
    mkdir(dir.c_str(), 0777);
    int fd = open((dir + "/.greenish_cc").c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0666);
    if (fd >= 0) close(fd);
}

extern "C" void purplish_jailbreak(void) {
    int s = g_jb_state.load();
    if (s == JB_DOWNLOADING || s == JB_PENDING || s == JB_INSTALLING) return;
    g_jb_state = JB_DOWNLOADING;
    g_jb_progress = 0;
    std::thread([] {
        pthread_setname_np("jailbreak");
        std::string err, dst = bootstrap_path();
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(dst).parent_path(), ec);
        if (!ipsw::fetch_bootstrap(ipsw::cydia_bootstrap_ios6(), env_or("PURPLISH_BOOTSTRAP", ""), dst,
                                   [](uint64_t d, uint64_t n) { g_jb_progress = n ? (double)d / n : 0; return true; }, &err)) {
            jb_fail(err);
            return;
        }
        close(open(jailbreak_flag().c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
        g_jb_state = JB_PENDING;
        int ph = g_ui_phase.load();
        if (rootfs_pushed()) { jb_fail("not with the pushed package"); unlink(jailbreak_flag().c_str()); return; }
        if (g_boot_ov.empty()) { LOG("Jailbreak: Cydia is installed when iOS starts"); return; }
        if (ph == UI_OFF) { jailbreak_overlay_now(); return; }
        if ((ph == UI_BOOTING || ph == UI_PRIMING) && ios_user_request_reboot(0)) LOG("Jailbreak: restarting iOS to install Cydia");
        else LOG("Jailbreak: Cydia is installed when iOS next starts");
    }).detach();
}

// UI poll: state (JB_*), progress 0...1 (download / unpack), buf = the error when failed. Jailbroken or not is read
// from the overlay, so it follows Erase iPhone.
extern "C" int purplish_jailbreak_poll(double* progress, char* buf, size_t n) {
    buf[0] = 0;
    *progress = g_jb_progress.load();
    int s = g_jb_state.load();
    if (s == JB_FAILED) {
        std::lock_guard<std::mutex> lk(g_jb_mu);
        strlcpy(buf, g_jb_error.c_str(), n);
    } else if (s == JB_NONE || s == JB_DONE) {
        if (rootfs_pushed()) return JB_NONE;
        if (access(jailbreak_flag().c_str(), F_OK) == 0) return JB_PENDING;   // set in an earlier app run
        bool jb = access(erase_flag().c_str(), F_OK) != 0 && ipsw::overlay_jailbroken(ipsw_pkg_dir() + "/overlay");
        int was = s;
        s = jb ? JB_DONE : JB_NONE;
        g_jb_state.compare_exchange_strong(was, s);   // not over a jailbreak started meanwhile
    }
    return s;
}

// ---- Safe Mode (Settings > Restart in Safe Mode, jailbroken only) ----
// Substrate's own crash marker (ipsw::queue_substrate_safe_mode), written into the overlay while iOS is down like
// the jailbreak (flag .safemode): now if iOS is off, else iOS restarts for it, else at the next start. SpringBoard then
// starts without tweaks, so a tweak that breaks it (without crashing it) can be removed in Cydia.
static std::string safemode_flag(void) { return ipsw_pkg_dir() + "/.safemode"; }
static void safemode_overlay_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    if (g_boot_ov.empty() || rootfs_pushed() || access(safemode_flag().c_str(), F_OK) != 0) return;
    if (ipsw::queue_substrate_safe_mode(g_boot_ov)) LOG("Safe Mode: SpringBoard starts without tweaks");
    else LOG("Safe Mode: could not write the Substrate marker in %s", g_boot_ov.c_str());
    unlink(safemode_flag().c_str());
}

extern "C" void purplish_safe_mode(void) {
    close(open(safemode_flag().c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));
    int ph = g_ui_phase.load();
    if (g_boot_ov.empty()) { LOG("Safe Mode: applied when iOS starts"); return; }
    if (ph == UI_OFF) { safemode_overlay_now(); return; }
    if ((ph == UI_BOOTING || ph == UI_PRIMING) && ios_user_request_reboot(0)) LOG("Safe Mode: restarting iOS");
    else LOG("Safe Mode: applied when iOS next starts");
}

extern "C" bool purplish_safe_mode_pending(void) { return access(safemode_flag().c_str(), F_OK) == 0; }

static void* emu_thread(void*) {
    pthread_setname_np("emu main");
    perf_note_qos("emulator");
    if (int probe = atoi(env_or("PURPLISH_GLPROBE", "0").c_str())) gl_probe(probe);
    // 1-2. Pool was prepared during static init (see early_ctor); report it.
    std::string mb = g_pool_mb;
    double prep_ms = (g_main_t - g_ctor_t) * 1e3;
    size_t live = 0, hw = 0, sz = 0;
    bool pool = purplish_jit_pool_usage(&live, &hw, &sz);
    LOG("JIT pool %s MB: static-init prepare window %.0f ms (ctor->main), pool %s (%zu MB), traced at ctor %d",
        mb.c_str(), prep_ms, pool ? "on" : "OFF", sz >> 20, g_ctor_traced);
    if (FILE* f = fopen((g_docs + "/footprint.log").c_str(), "a")) {
        fprintf(f, "t=0.0 s phys_footprint=%.1f MB os_proc_available_memory=%.1f MB before-prepare (ctor)\n", g_ctor_fp, g_ctor_av);
        fprintf(f, "t=%.1f s phys_footprint=%.1f MB os_proc_available_memory=%.1f MB after-prepare (main) pool=%sMB prepare_ms=%.0f\n",
                g_main_t - g_ctor_t, g_main_fp, g_main_av, mb.c_str(), prep_ms);
        fclose(f);
    }
    // JIT already there (LiveContainer launched with JIT, or StikDebug enabled it and left): no StikDebug trip.
    const bool granted = !is_traced() && purplish_jit_granted();
    if (granted) LOG("JIT already enabled (CS_DEBUGGED, no debugger): skipping StikDebug");
    if (!is_traced() && !granted) {
        // Late attach: StikDebug (or run.sh's lldb) attaches after launch. Wait for it, then prepare the pool.
        // PURPLISH_NO_STIK=1: just wait.
        // Built-in StikJIT when it can run (iOS 17.4+, pairing file), StikDebug when the user always uses it,
        // else nothing: the UI asks (Use StikDebug / Use Pairing File) and acts. PURPLISH_NO_BUILTIN_JIT=1: StikDebug.
        g_ui_phase = UI_JIT;
        sleep(1);   // let the scene become active first (open: from an inactive app is dropped; extensions too)
        const int how = getenv("PURPLISH_NO_STIK") ? -1 : getenv("PURPLISH_NO_BUILTIN_JIT") ? 1 : purplish_builtin_jit_start();
        LOG(how == 0 ? "Waiting for JIT: built-in StikJIT helper attaching (LocalDevVPN)..."
            : how == 1 ? "Waiting for JIT debugger: opening StikDebug (or run apprt/ios/run.sh)..."
                       : "Waiting for JIT: no debugger yet (StikDebug, a pairing file, or apprt/ios/run.sh)");
        if (how == 1) purplish_open_jit_helper();
        stage(kLaunchOk);   // the app is up and only waits; a debugger that kills it later is a new start-up
        double w0 = now_s();
        // Pre-iOS 26: a debugger that attaches and detaches at once (TrollStore "Open with JIT") leaves only CS_DEBUGGED.
        while ((!is_traced() || !cs_debugged()) && !purplish_jit_granted()) usleep(100000);
        LOG("debugger attached after %.1f s", now_s() - w0);
        usleep(200000);   // let the debugger finish attaching before the first brk
    }
    g_ui_phase = UI_PREPARING;
    if (!pool) {
        // Late setup reads the env now, so Documents/purplish.env PURPLISH_POOL_MB=<n> applies here.
        if (const char* pm = getenv("PURPLISH_POOL_MB"); pm && *pm) setenv("IOSUSER_JIT_POOL_MB", pm, 1);
        pool = purplish_jit_pool_setup_late();
        purplish_jit_pool_usage(&live, &hw, &sz);
        LOG("JIT pool late setup: %s (%zu MB)", pool ? "on" : "FAILED", sz >> 20);
    }
    static const bool txm = [] { char v[32] = {}; size_t vn = sizeof v - 1;
                                 return sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26; }();
    // 2b. Check the pool runs code while the debugger is still here to prepare it again: the helper reports no
    // prepare failure, and booting on an unprepared pool dies at the first JIT block (KERN_CODESIGN_ERROR).
    // Logged before the check: a launch killed inside it still says which mode it tried and why (previous run).
    LOG("JIT mode: %s (%s)", purplish_jit_mode(), purplish_jit_mode_reason());
    // iOS 26+ has one mode (dual, debugger-blessed) and the check cannot hang there any more (it looks at the pages
    // before calling), so a safe start has nothing to avoid: check and boot as usual. 2026-12-13: a launch quit while
    // the check hung made the next launch refuse a pool that was blessed and working.
    if (pool && g_safe_start && txm) LOG("Safe start on iOS 26+: same JIT mode as always, checking the pool as usual.");
    if (pool && g_safe_start && !txm) {
        LOG("Safe start: JIT pool check skipped, the emulator will not start this time.");
        pool = false;
    } else if (pool) {
        stage("jit verify: start");
        const bool runs = purplish_jit_pool_verify(is_traced() && txm);
        LOG("JIT pool check: %s, %s", runs ? "runs code" : "FAILED, the pool does not run code", purplish_jit_mode());
        if (!runs) pool = false;
    }
    // 3. Detach the debugger (none when JIT was already granted: the brk would SIGTRAP).
    // Before iOS 26 only jit26.py / StikDebug speak the brk protocol; TrollStore's "Open with JIT" helper does not, and
    // its brk SIGTRAPs us (trollstorehelper "returned 3"). CS_DEBUGGED is all pre-TXM JIT needs: leave the debugger be.
    if (is_traced() && !txm) LOG("debugger attached, pre-iOS 26: no detach request (CS_DEBUGGED is enough)");
    if (is_traced() && txm) {
        purplish_jit_detach();
        for (int i = 0; i < 100 && is_traced(); i++) usleep(50000);
        LOG("debugger %s", is_traced() ? "STILL ATTACHED" : "detached");
    }
    if (!pool) {
        g_ui_phase = UI_FAILED;
        LOG("JIT memory setup failed. Quit Purplish, then open it again from StikDebug.");
        stage(kLaunchOk);
        return nullptr;
    }
    footprint_line("after-detach");
    purplish_jit_pool_probe(g_docs.c_str());   // give-back / TXM device probe, then initial give-back (run.log [jitprobe])
    footprint_line("after-probe");
    stage(kLaunchOk);
    return boot_thread(nullptr);
}

// After JIT: the device's package, the pick, the boot. Also the start of a run for another device (switch_device).
static void* boot_thread(void*) {
    pthread_setname_np("emu main");
    // 3b. iOS package (may download ~0.9 GB), after JIT: the app is back in front once StikDebug has attached and the
    // debugger is gone, so the download runs in the foreground and the restore flows straight into the first boot.
    std::vector<std::string> args;
    std::string ga = env_or("PURPLISH_ARGS", "");
    // 4. Boot mode waits until the device is picked in the startup list (purplish_start); test mode,
    // scripted runs and PURPLISH_AUTOSTART=1 start at once. The wait counts toward the idle below.
    // Until then the UI may switch devices (purplish_set_profile), each with its own package.
    double idle = g_switched ? 0 : atof(env_or("PURPLISH_IDLE_S", "6").c_str());
    bool prime;
    for (;;) {
        g_profile_changed = false;
        g_just_restored = false;
        if (!ensure_rootfs()) continue;
        // A restore that just finished goes straight on to its first boot (part of installing; no pick needed).
        // Never otherwise: an unprimed package (another device) or a queued erase still waits for Power On.
        prime = ga.empty() && needs_prime();
        if (ga.empty() && !g_just_restored && env_or("PURPLISH_SCRIPT", "").empty() && env_or("PURPLISH_AUTOSTART", "0") != "1") {
            g_ui_phase = UI_READY;
            LOG("Ready: pick the device to start iOS");
            double w0 = now_s();
            while (!g_start_picked && !g_profile_changed) usleep(50000);
            idle -= now_s() - w0;
            if (g_start_picked) LOG("device picked after %.1f s", now_s() - w0);
        }
        if (fix_profile()) break;
        g_start_picked = false;   // a tap for the old device does not boot the new one
    }
    g_ui_phase = UI_BOOTING;
    // Idle a little (footprint of the prepared pool alone), then run the guest.
    if (idle > 0) usleep((useconds_t)(idle * 1e6));
    if (!ga.empty()) {
        // Test mode: Documents/root (dyld + shared cache + native/tests), one tool.
        std::string root = g_docs + "/root", ov = g_docs + "/overlay";
        [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:ov.c_str()] error:nil];
        args = {"ios-user", "--root", root, "--overlay", ov, "--profile", profile_name(), "--net", "off"};
        if (access((root + "/DeviceTree.bin").c_str(), R_OK) == 0) { args.push_back("--devicetree"); args.push_back(root + "/DeviceTree.bin"); }
        for (size_t p = 0; p < ga.size();) {
            size_t q = ga.find(' ', p);
            if (q == std::string::npos) q = ga.size();
            if (q > p) args.push_back(ga.substr(p, q - p));
            p = q + 1;
        }
    } else {
        // Boot mode: the iOS 6.1.3 package pushed by ~/Developer/ios-device-rootfs/tools/push.sh.
        std::string pkg, ovp;
        if (!prepare_package(pkg, ovp)) { g_ui_phase = UI_FAILED; return nullptr; }
        g_boot_pkg = pkg; g_boot_ov = ovp;
        // Precompiled system code (native/cpu/jit_pcache.cpp; A32 and A64, every iOS version). The first boot of a
        // restored package records it (system daemons, shared cache, dyld; not apps) into the package directory;
        // later boots install those blocks instead of translating them. A new app build re-records on its next boot.
        // Erase Device deletes it with the package. Off unless Settings turns it on (PURPLISH_PCACHE=1 for the picked device, read again at
        // every boot) and resets it (purplish_pcache_reset).
        if (!g_pcache_user_env) {
            if (pcache_enabled()) {
                const std::string pc = pkg + "/jit.pcache";
                setenv("IOSUSER_JIT_PCACHE", pc.c_str(), 1);
                LOG("Precompiled system code: %s", access(pc.c_str(), R_OK) == 0 ? "present (used if made by this build)" : "none yet (this boot records it)");
            } else {
                unsetenv("IOSUSER_JIT_PCACHE");
            }
        }
        jailbreak_overlay_now();   // queued before this boot
        safemode_overlay_now();
        if (seed_app_installer(pkg, ovp)) {
            std::lock_guard<std::mutex> lk(g_ipa_mu);
            g_overlay = ovp;
            drop_ipa_leftovers_locked(g_overlay);
        }
        args = {"ios-user", "--root", pkg + "/rootfs", "--overlay", ovp, "--devicetree", pkg + "/DeviceTree.bin",
                "--profile", profile_name(), "--net", env_or("PURPLISH_NET", "on"),
                "--gl", env_or("PURPLISH_GL", os_major() == "1" || os_major() == "2" ? "off" : "on"),   // iPhone OS 1.x/2.x: no GL override (armv6, no shared cache)
                "--on-reboot", "warm",
                "--png-dir", g_docs + "/png", "--png-every", env_or("PURPLISH_PNG_EVERY", "0")};   // debug frames off by default: a PNG encode every 10 s is CPU and flash for nothing
        std::string script = env_or("PURPLISH_SCRIPT", "");
        if (!script.empty()) { args.push_back("--script"); args.push_back(g_docs + "/" + script); }
        args.push_back("/sbin/launchd");
        if (prime && atof(env_or("PURPLISH_PRIME_S", "0").c_str()) <= 0) {
            close(open(primed_stamp().c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644));   // new install: straight to Setup.app
        } else if (prime && !rootfs_pushed()) {
            g_build_progress = 0;
            g_ui_phase = UI_PRIMING;
            pthread_t pt;
            pthread_create(&pt, nullptr, prime_thread, nullptr);
            pthread_detach(pt);
        }
    }
    std::string line;
    for (auto& a : args) line += a + " ";
    LOG("ios_user_main %s", line.c_str());
    if (perf::on) {   // aligns perf t= with the emulator's clock (--script times, [glue] lines)
        char b[96];
        snprintf(b, sizeof b, "[perf-mark] emulator start (app t=%.2f)", now_s() - g_t0);
        perf::note(b);
    }
    std::vector<char*> av;
    for (auto& a : args) av.push_back((char*)a.c_str());
    av.push_back(nullptr);
    int rc = ios_user_main((int)args.size(), av.data());   // usually _exit()s at guest exit
    g_ui_phase = UI_FAILED;
    LOG("iOS stopped (ios_user_main returned %d). Quit Purplish and open it again.", rc);
    footprint_line("emulator-returned");
    return nullptr;
}

// Fatal end of the run (native/main.cpp finish, JIT cache exhausted): show it, keep the app open for Share Log.
extern "C" bool ios_user_fatal_ui(void) { return true; }
extern "C" void ios_user_fatal_hook(int code, const char* why) {
    footprint_line("fatal");
    g_ui_phase = UI_FAILED;
    if (strstr(why, "JIT cache"))
        LOG("iOS stopped: out of JIT cache. Pick a bigger size in Settings > Graphics > JIT Cache, then open Purplish again.");
    else
        LOG("iOS stopped: %s (code %d). Share Log from Settings, then quit Purplish and open it again.", why, code);
    for (;;) pause();
}

extern "C" void purplish_on_first_frame(void) { footprint_line("FIRST-FRAME (exact)"); }

static void* footprint_thread(void*) {
    pthread_setname_np("footprint");
    uint64_t seen = 0;
    for (;;) {
        uint64_t f = purplish_frames_presented();
        char tag[64];
        snprintf(tag, sizeof tag, "frames=%llu%s", (unsigned long long)f, f && !seen ? " FIRST-FRAME" : "");
        seen = f;
        footprint_line(tag);
        sleep(5);
    }
    return nullptr;
}

@interface SD : UIResponder <UIWindowSceneDelegate> @property UIWindow* window; @end
@implementation SD
- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)opts {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene*)scene];
    // SwiftUI layer (ui/Sources via Bridge.swift): startup page, phone screen, Home button, side-button menu.
    self.window.rootViewController = (__bridge_transfer UIViewController*)purplish_make_root_vc();
    [self.window makeKeyAndVisible];
    [self scene:scene openURLContexts:opts.URLContexts];
}
// "Open in Purplish" / share sheet with an .ipa (Info.plist CFBundleDocumentTypes): copy it in, queue it for iOS.
- (void)scene:(UIScene*)scene openURLContexts:(NSSet<UIOpenURLContext*>*)ctxs {
    for (UIOpenURLContext* c in ctxs) {
        NSURL* u = c.URL;
        if (!u.isFileURL || [u.pathExtension caseInsensitiveCompare:@"ipa"] != NSOrderedSame) continue;
        BOOL scoped = [u startAccessingSecurityScopedResource];
        NSString* tmp = [NSTemporaryDirectory() stringByAppendingPathComponent:u.lastPathComponent];
        [NSFileManager.defaultManager removeItemAtPath:tmp error:nil];
        NSError* err = nil;
        BOOL ok = [NSFileManager.defaultManager copyItemAtURL:u toURL:[NSURL fileURLWithPath:tmp] error:&err];
        if (scoped) [u stopAccessingSecurityScopedResource];
        if (ok) purplish_install_ipa(tmp.UTF8String);
        else LOG("IPA %s: %s", u.lastPathComponent.UTF8String, err.localizedDescription.UTF8String);
        // Files the system put in Documents/Inbox for us: not needed once copied.
        if ([u.path containsString:@"/Documents/Inbox/"]) [NSFileManager.defaultManager removeItemAtURL:u error:nil];
    }
}
#ifdef PURPLISH_HAVE_GLES
// GL commands from a backgrounded app get it killed: gate the GL host on the scene state (a scene-based app gets
// these instead of the app delegate's). Resign-active blocks new GL calls and drains the running ones (glFinish)
// before the app can reach the background. Idempotent; the UIApplication notifications (AD) call it too.
- (void)sceneWillResignActive:(UIScene*)s { gles_host_set_app_active(0); LOG_QUIET("inactive: GL gated"); }
- (void)sceneDidEnterBackground:(UIScene*)s { gles_host_set_app_active(0); }
- (void)sceneDidBecomeActive:(UIScene*)s { gles_host_set_app_active(1); LOG_QUIET("active: GL open"); }
#endif
@end

@interface AD : UIResponder <UIApplicationDelegate> @end
@implementation AD
- (BOOL)application:(UIApplication*)a didFinishLaunchingWithOptions:(NSDictionary*)o {
    g_t0 = g_ctor_t;
    g_docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject.UTF8String;
    mkdir((g_docs + "/Store").c_str(), 0755);   // stock App Store's installable IPAs (store_server.h): shows in Files at once
    // run.log gets the emulator's and the guest's stdout/stderr (guest fds 1/2 pass through to the host's).
    unlink((g_docs + "/footprint.log").c_str());
    // Keep the last run's log: after iOS kills the app (jetsam) the user reopens it to share, and Share Log
    // (ui/Sources/Pages.swift RunLog) sends run.prev.log too.
    rename((g_docs + "/run.log").c_str(), (g_docs + "/run.prev.log").c_str());
    int fd = open((g_docs + "/run.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    LOG("launched, pid %d, docs %s", getpid(), g_docs.c_str());
    if (g_safe_start) {
        LOG("The last launch closed while starting. Safe start: JIT stays off this time. Share the log, then open Purplish again.");
        if (FILE* f = fopen((g_docs + "/stage.prev.log").c_str(), "r")) {
            char ln[512];
            while (fgets(ln, sizeof ln, f)) { ln[strcspn(ln, "\n")] = 0; LOG_QUIET("  last launch: %s", ln); }
            fclose(f);
        }
    }
    LOG("%s", g_selfjit);
    LOG("%s", g_pool_why);
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil
        queue:nil usingBlock:^(NSNotification*) { footprint_line("MEMORY WARNING from iOS"); relieve_memory("memory warning"); }];
    // Documents/purplish.env: KEY=VALUE lines set before the emulator starts (A/B switches run.sh does not
    // forward, e.g. PURPLISH_HOSTVSYNC=0). Missing or empty: nothing.
    if (FILE* f = fopen((g_docs + "/purplish.env").c_str(), "r")) {
        char ln[256];
        while (fgets(ln, sizeof ln, f)) {
            ln[strcspn(ln, "\r\n")] = 0;
            char* eq = strchr(ln, '=');
            if (ln[0] == '#' || !eq || eq == ln) continue;
            *eq = 0;
            setenv(ln, eq + 1, 1);
            LOG("env %s=%s (purplish.env)", ln, eq + 1);
        }
        fclose(f);
    }
    // PURPLISH_PERF from purplish.env (the UI's Performance Log switch): early_ctor only saw the launch env.
    if (const char* pe = getenv("PURPLISH_PERF"); pe && atoi(pe) != 0 && !getenv("IOSUSER_PERF")) {
        setenv("IOSUSER_PERF", "1", 1);
        setenv("IOSUSER_PERF_LOG", (g_docs + "/perf.log").c_str(), 1);
    }
    perf::init();   // idempotent (perf.cpp's static initializer normally did it already, from early_ctor's env)
    if (perf::on) {
        perf::set_line_extra(perf_line_extra);
        char b[96];
        snprintf(b, sizeof b, "[perf-thermal] state=%s (launch, app t=%.2f)", thermal_name(NSProcessInfo.processInfo.thermalState), now_s() - g_t0);
        perf::note(b);
        [NSNotificationCenter.defaultCenter addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil queue:nil
                                                    usingBlock:^(NSNotification*) {
            char m[96];
            snprintf(m, sizeof m, "[perf-thermal] state=%s (changed, app t=%.2f)", thermal_name(NSProcessInfo.processInfo.thermalState), now_s() - g_t0);
            perf::note(m);
        }];
        LOG("perf logger on: %s/perf.log", g_docs.c_str());
    }
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification*) { pcache_checkpoint_background(); relieve_memory("background"); }];
    // Back in the foreground after a suspension: the host network may have changed and iOS may have defuncted the
    // guest's sockets (net::network_resume). Off the main thread: it takes the kernel lock.
    [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:NSOperationQueue.mainQueue
                                                usingBlock:^(NSNotification*) {
        ipa_server_resume();   // the App Store's server: its listener may be defunct too
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ ios_user_network_resume(); });
    }];
#ifdef PURPLISH_HAVE_GLES
    NSNotificationCenter* nc = NSNotificationCenter.defaultCenter;
    for (NSNotificationName n in @[UIApplicationWillResignActiveNotification, UIApplicationDidEnterBackgroundNotification])
        [nc addObserverForName:n object:nil queue:nil usingBlock:^(NSNotification*) { gles_host_set_app_active(0); }];
    [nc addObserverForName:UIApplicationDidBecomeActiveNotification object:nil queue:nil
                usingBlock:^(NSNotification*) { gles_host_set_app_active(1); }];
#endif
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_UTILITY, 0);   // footprint sampler: host-only, off the render path
    pthread_create(&th, &at, footprint_thread, nullptr);
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_DEFAULT, 0);   // emulator: default class (as before)
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_create(&th, &at, emu_thread, nullptr);
    pthread_attr_destroy(&at);
    return YES;
}
- (UISceneConfiguration*)application:(UIApplication*)a configurationForConnectingSceneSession:(UISceneSession*)s options:(UISceneConnectionOptions*)o {
    UISceneConfiguration* c = [[UISceneConfiguration alloc] initWithName:@"Default" sessionRole:s.role];
    c.delegateClass = [SD class];
    return c;
}
@end

// Launch breadcrumbs in Documents/stage.log (before anything else can go wrong).
static void stage(const char* s) {
    const char* h = getenv("HOME");
    if (!h) return;
    std::string p = std::string(h) + "/Documents/stage.log";
    int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { write(fd, s, strlen(s)); write(fd, "\n", 1); close(fd); }
}

// ---- Start-up step trail and safe start ----
// Documents/stage.log holds this launch's steps (stage() here, jit_step() in native/cpu/dual_map.cpp), each written
// straight to the file, so a launch that iOS kills outright (no crash handler runs) still shows how far it got.
// "launch ok" marks start-up as done (JIT set up, or waiting for a debugger). A trail that starts with kStageTag and
// does not end with "launch ok" belongs to a launch that died while starting: it is kept as stage.prev.log, copied
// into run.log, and this launch is a safe start (dual-map pool, no JIT pool check, so no emulator start), which opens
// the app so the log can be shared. The launch after a safe start is a normal one again.
static const char kStageTag[] = "stage v2";
static char g_stage_path[1024];   // for the crash handler (no allocation there)
static struct sigaction g_old_crash[32];
static void crash_note(int sig, siginfo_t* si, void* ctx) {
    // Async-signal-safe: hex by hand, one write.
    char b[128]; size_t n = 0;
    auto put = [&](const char* t) { while (*t && n < sizeof b - 1) b[n++] = *t++; };
    auto hex = [&](uint64_t v) { put("0x"); char t[17]; int i = 16; t[i] = 0; do { t[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v && i); put(t + i); };
    put("crash: signal "); char d[4] = {(char)('0' + sig / 10), (char)('0' + sig % 10), 0}; put(sig < 10 ? d + 1 : d);
    put(" pc "); hex(ctx ? ((ucontext_t*)ctx)->uc_mcontext->__ss.__pc : 0);
    put(" addr "); hex((uint64_t)(si ? si->si_addr : nullptr));
    b[n++] = '\n';
    if (g_stage_path[0]) { int fd = open(g_stage_path, O_WRONLY | O_CREAT | O_APPEND, 0644); if (fd >= 0) { write(fd, b, n); close(fd); } }
    // Then whatever handled it before (default: the crash iOS reports).
    if (sig > 0 && sig < 32) sigaction(sig, &g_old_crash[sig], nullptr);
    if (sig == SIGABRT) raise(sig);
}
static void stage_start(const char* home) {
    if (!home) return;
    const std::string dir = std::string(home) + "/Documents/";
    snprintf(g_stage_path, sizeof g_stage_path, "%sstage.log", dir.c_str());
    std::string prev;
    if (FILE* f = fopen(g_stage_path, "r")) {
        char ln[512];
        while (fgets(ln, sizeof ln, f)) prev += ln;
        fclose(f);
    }
    std::string last = prev;
    while (!last.empty() && last.back() == '\n') last.pop_back();
    if (size_t nl = last.rfind('\n'); nl != std::string::npos) last = last.substr(nl + 1);
    g_safe_start = prev.compare(0, sizeof kStageTag - 1, kStageTag) == 0 && last != kLaunchOk;
    if (g_safe_start) {
        rename(g_stage_path, (dir + "stage.prev.log").c_str());
        if (!getenv("PURPLISH_JIT_MODE")) setenv("PURPLISH_JIT_MODE", "dual", 1);   // no commpage read, no MAP_JIT
    } else {
        unlink(g_stage_path);
    }
    stage(kStageTag);
    if (g_safe_start) stage("safe start: the previous launch died while starting (stage.prev.log)");
    struct sigaction sa = {};
    sa.sa_sigaction = crash_note;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(sig, &sa, &g_old_crash[sig]);
}
static void skip_jit_brk(int sig, siginfo_t*, void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    if (*(const uint32_t*)pc == 0xD421E1A0u) { uc->uc_mcontext->__ss.__pc = pc + 4; return; }   // brk #0xf00d
    signal(SIGTRAP, SIG_DFL);   // any other trap: default action on return
}

// ---- Self-JIT (TrollStore, iOS < 26) ----
// A TrollStore install can carry Purplish-trollstore.entitlements (no-sandbox, task_for_pid-allow, cs.debugger,
// persona-mgmt). Then the app spawns itself as a helper ("--purplish-jit-helper <pid>") that ptrace-attaches to
// the app and detaches: XNU's attach calls cs_allow_invalid() on the target, which sets CS_DEBUGGED, the same
// state TrollStore's "Open with JIT" (or StikDebug) leaves. purplish_jit_granted() then holds and the pool is
// prepared with no brk handshake. Sideloaded builds are sandboxed: the spawn fails and nothing changes.
extern "C" int ptrace(int req, pid_t pid, caddr_t addr, int data);
extern "C" int posix_spawnattr_set_persona_np(const posix_spawnattr_t*, uid_t, uint32_t);
extern "C" int posix_spawnattr_set_persona_uid_np(const posix_spawnattr_t*, uid_t);
extern "C" int posix_spawnattr_set_persona_gid_np(const posix_spawnattr_t*, uid_t);
static const char kJitHelperArg[] = "--purplish-jit-helper";

// Helper side: attach, let the stop land, detach, continue the app. Exit status 0 = attached.
[[noreturn]] static void jit_helper_main(pid_t target) {
    enum { PT_DETACH_ = 11, PT_ATTACHEXC_ = 14 };
    if (ptrace(PT_ATTACHEXC_, target, nullptr, 0) != 0) _exit(errno ? errno : 1);
    // PT_DETACH fails until the target has stopped; a tracer exiting while still attached kills the target.
    for (int i = 0; i < 100; i++) {
        if (ptrace(PT_DETACH_, target, nullptr, 0) == 0) {
            kill(target, SIGCONT);   // the attach's SIGSTOP must not leave the app stopped
            _exit(0);
        }
        usleep(20000);
    }
    _exit(2);
}

static int spawn_jit_helper(bool as_root) {
    char exe[PATH_MAX]; uint32_t n = sizeof exe;
    if (_NSGetExecutablePath(exe, &n) != 0) return -1;
    char pid[16]; snprintf(pid, sizeof pid, "%d", getpid());
    char* argv[] = {exe, (char*)kJitHelperArg, pid, nullptr};
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    if (as_root) {
        posix_spawnattr_set_persona_np(&attr, 99, 1 /* POSIX_SPAWN_PERSONA_FLAGS_OVERRIDE */);
        posix_spawnattr_set_persona_uid_np(&attr, 0);
        posix_spawnattr_set_persona_gid_np(&attr, 0);
    }
    pid_t child = 0;
    int rc = posix_spawn(&child, exe, nullptr, &attr, argv, *_NSGetEnviron());
    posix_spawnattr_destroy(&attr);
    if (rc != 0) return rc;
    int st = 0;
    for (int i = 0; i < 50; i++) {   // up to 5 s; WNOHANG so the attach's stop/continue cannot wedge us
        pid_t r = waitpid(child, &st, WNOHANG);
        if (r == child) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0 && errno != EINTR) return -1;
        usleep(100000);
    }
    kill(child, SIGKILL);
    waitpid(child, &st, 0);
    return -1;
}

// App side, from early_ctor: get CS_DEBUGGED ourselves when nothing gave it. PURPLISH_NO_SELFJIT=1 skips it.
static void try_self_jit(void) {
    const char* skip = getenv("PURPLISH_NO_SELFJIT") ? "PURPLISH_NO_SELFJIT" : is_traced() ? "debugger attached"
                     : cs_debugged() ? "JIT already on (CS_DEBUGGED)" : nullptr;
    char v[32] = {}; size_t vn = sizeof v - 1;
    if (!skip && (sysctlbyname("kern.osproductversion", v, &vn, nullptr, 0) != 0 || atoi(v) >= 26)) skip = "iOS 26+ (debugger only)";
    if (skip) { snprintf(g_selfjit, sizeof g_selfjit, "self-jit: skipped, %s", skip); stage(g_selfjit); return; }
    int rc = spawn_jit_helper(false);
    int rc_root = 0;
    if (rc != 0 && !cs_debugged()) rc_root = spawn_jit_helper(true);
    // rc: posix_spawn error (1 EPERM = sandboxed, not a TrollStore install) or the helper's exit (ptrace errno, 2 = no detach).
    uint32_t csf = 0;
    csops(getpid(), 0 /* CS_OPS_STATUS */, &csf, sizeof csf);   // logged: what a jailbreak leaves set, for JIT checks
    snprintf(g_selfjit, sizeof g_selfjit, "self-jit: helper rc=%d root rc=%d csflags=%#x -> %s", rc, rc_root, csf,
             cs_debugged() ? "JIT ON" : "no JIT (needs built-in JIT / StikDebug)");
    stage(g_selfjit);
}

// Automatic JIT pool size (MB). Keep in step with JitCache.auto in ui/Sources/Model.swift.
// The pool is a reservation, not RAM: purplish_jit_pool_probe gives every page prepare dirtied back to iOS, and
// pages count again only while they hold code. How much may be resident is the JIT memory governor's job
// (native/cpu/dual_map.cpp: os_proc_available_memory, refuses new code memory before jetsam would act), so
// the size is set by address space (RX + RW alias = 2x; ~7 GB free VA on an 8 GB phone) and RAM tier only.
static int auto_pool_mb(bool is64) {
    uint64_t ram = 0; size_t n = sizeof ram;
    sysctlbyname("hw.memsize", &ram, &n, nullptr, 0);
    const int gb = (int)((ram + (512ull << 20)) >> 30);
    // hw.memsize is below the marketed size (8 GB iPhone 16 Pro: ~7.4 GiB), so tiers start at marketed - 1.
    // 64-bit guests (A7 profiles, iOS 7/8): ~90 tasks and a 156 MB shared-cache space at Home.
    if (is64) return gb >= 7 ? 1024 : gb >= 6 ? 512 : gb >= 4 ? 384 : 192;
    return gb >= 7 ? 768 : gb >= 6 ? 512 : gb >= 3 ? 256 : 128;   // 3 GB (iPhone 8 Plus): 128 filled up in App Store
}

__attribute__((constructor(101))) static void early_ctor(void) {
    {
        // JIT helper process: do the attach and exit before any other initializer of this image runs.
        int argc = *_NSGetArgc(); char** argv = *_NSGetArgv();
        if (argc == 3 && strcmp(argv[1], kJitHelperArg) == 0) jit_helper_main((pid_t)atoi(argv[2]));
    }
    // Jailbreak install (/var/jb/Applications, apprt/ios/deb.sh): no data container, so HOME is the shared
    // /var/mobile. Give the app a home of its own; Foundation (NSHomeDirectory, the Documents path) follows
    // CFFIXED_USER_HOME. Not container-required instead: that sandboxes posix_spawn, and the self-JIT helper needs it.
    if (const char* h0 = getenv("HOME"); h0 && !strcmp(h0, "/var/mobile")) {
        static const char kJbHome[] = "/var/mobile/Library/Purplish";
        mkdir(kJbHome, 0755);
        mkdir("/var/mobile/Library/Purplish/Documents", 0755);
        mkdir("/var/mobile/Library/Purplish/Library", 0755);
        mkdir("/var/mobile/Library/Purplish/Library/Caches", 0755);
        mkdir("/var/mobile/Library/Purplish/Library/Application Support", 0755);
        mkdir("/var/mobile/Library/Purplish/tmp", 0755);
        setenv("HOME", kJbHome, 1);
        setenv("CFFIXED_USER_HOME", kJbHome, 1);
        setenv("TMPDIR", "/var/mobile/Library/Purplish/tmp/", 1);
    }
    const char* h = getenv("HOME");
    stage_start(h);
    stage("ctor");
    // PURPLISH_PERF=1 -> the emulator's IOSUSER_PERF (read by perf.cpp's static initializer, after this one).
    // Off: drop a previous run's perf.log so run.sh does not fetch a stale one.
    if (h) {
        std::string pl = std::string(h) + "/Documents/perf.log";
        const char* pe = getenv("PURPLISH_PERF");
        if (pe && atoi(pe) != 0) {
            setenv("IOSUSER_PERF", "1", 1);
            setenv("IOSUSER_PERF_LOG", pl.c_str(), 1);
        } else {
            unlink(pl.c_str());
        }
    }
    g_ctor_t = now_s();
    footprint(&g_ctor_fp, &g_ctor_av);
    try_self_jit();
    // Wait up to 15 s for apprt/ios/run.sh's debugger (it attaches ~2 s after launch). Longer would trip the
    // launch watchdog when the user taps the icon.
    // Documents/jit-wait.txt (one integer, seconds) overrides the 3 s. A debugger that attaches later is
    // waited for in emu_thread (late pool setup), so this wait is only an optimisation for run.sh.
    int wait_s = 3;
    if (h) {
        if (FILE* wf = fopen((std::string(h) + "/Documents/jit-wait.txt").c_str(), "r")) {
            int v = 0;
            if (fscanf(wf, "%d", &v) == 1 && v >= 0 && v <= 600) wait_s = v;
            fclose(wf);
        }
    }
    double wait_t0 = now_s();
    if (!getenv("PURPLISH_NO_WAIT") && !cs_debugged())   // JIT already granted (TrollStore): no debugger coming
        for (int i = 0; i < wait_s * 10; i++) {
            int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
            struct kinfo_proc kp; size_t n = sizeof kp;
            if (sysctl(mib, 4, &kp, &n, NULL, 0) == 0 && (kp.kp_proc.p_flag & 0x800)) break;
            usleep(100000);
        }
    g_ctor_traced = is_traced();
    {
        char b[96];
        snprintf(b, sizeof b, "ctor: waited %.1f s of %d, traced=%d", now_s() - wait_t0, wait_s, g_ctor_traced);
        stage(b);
    }
    if (!g_ctor_traced) {
        // Debugger-less safeguard: brk #0xf00d (JIT prepare/detach requests) would kill the app with SIGTRAP.
        // Step over it instead; the pool stays unprepared and emu_thread refuses to start the emulator.
        struct sigaction sa = {};
        sa.sa_sigaction = skip_jit_brk;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGTRAP, &sa, nullptr);
    }
    // Pool size: launch env, else Documents/purplish.env (Settings > Performance > JIT Cache; main() reads the
    // rest of that file later, after static init has already set up the pool), else from RAM (auto_pool_mb).
    const char* pm = getenv("PURPLISH_POOL_MB");
    char saved[16] = {}, prof[64] = {};
    if (const char* p = getenv("PURPLISH_PROFILE")) strlcpy(prof, p, sizeof prof);
    if ((!pm || !*pm) && h) {
        if (FILE* ef = fopen((std::string(h) + "/Documents/purplish.env").c_str(), "r")) {
            char ln[256];
            while (fgets(ln, sizeof ln, ef)) {
                if (strncmp(ln, "PURPLISH_POOL_MB=", 17) == 0) { strlcpy(saved, ln + 17, sizeof saved); saved[strcspn(saved, "\r\n")] = 0; }
                if (strncmp(ln, "PURPLISH_PROFILE=", 17) == 0) strlcpy(prof, ln + 17, sizeof prof);
            }
            fclose(ef);
        }
        if (atoi(saved) > 0) pm = saved;
    }
    uint64_t ram = 0; size_t rn = sizeof ram;
    sysctlbyname("hw.memsize", &ram, &rn, nullptr, 0);
    const char* src = pm == saved ? "Settings" : pm && *pm ? "launch env" : "Automatic";
    if (pm && *pm && atoi(pm) > 0) strlcpy(g_pool_mb, pm, sizeof g_pool_mb);
    else snprintf(g_pool_mb, sizeof g_pool_mb, "%d", auto_pool_mb(strstr(prof, "n51ap") || strstr(prof, "n53ap")));
    snprintf(g_pool_why, sizeof g_pool_why, "JIT cache %s MB (%s; RAM %.1f GB, app may use %ld MB)", g_pool_mb, src,
             ram / 1073741824.0, (long)(os_proc_available_memory() >> 20));
    setenv("IOSUSER_JIT_POOL_MB", g_pool_mb, 1);
    g_ctor_t = now_s();
    stage(g_ctor_traced ? "ctor: traced" : "ctor: NOT traced");
}

int main(int argc, char* argv[]) {
    g_main_t = now_s();
    footprint(&g_main_fp, &g_main_av);
    stage("main");
    {   // A nil Metal device leaves SceneKit on GL (3D phone and screen black): say so in the log.
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        char b[160]; snprintf(b, sizeof b, "Metal device at main: %s", d ? d.name.UTF8String : "none");
        stage(b);
    }
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass([AD class])); }
}

// ---- Settings > Storage ----
// Where a profile's iOS package lives (it may not exist). false = profile unknown.
extern "C" bool purplish_package_dir(const char* profile, char* buf, int n) {
    if (!profile || !ipsw::known_firmware(profile) || n <= 0) return false;
    snprintf(buf, (size_t)n, "%s", pkg_dir_for(profile).c_str());
    return true;
}
// Deletes another device's / version's iOS (not the picked one: that goes through purplish_erase_device / _ios,
// which power it off first). user_only: its user data (overlay) only, so it starts fresh like Erase iPhone; else
// the whole package. 1 = done, 0 = refused (the picked one, unknown, pushed rootfs).
extern "C" int purplish_delete_package(const char* profile, bool user_only) {
    if (!profile || !ipsw::known_firmware(profile) || rootfs_pushed()) return 0;
    std::string dir = pkg_dir_for(profile);
    if (dir == ipsw_pkg_dir()) return 0;
    if (user_only) {
        // As an erase found at start (prepare_package): no overlay, not primed; the next start makes it again.
        remove_tree(dir + "/overlay");
        unlink((dir + "/overlay.primed").c_str());
        unlink((dir + "/.erase").c_str());
        unlink((dir + "/.jailbreak").c_str());
        unlink((dir + "/.safemode").c_str());
        LOG("Storage: user data of %s erased", profile);
    } else {
        remove_tree(dir);
        LOG("Storage: %s deleted", profile);
    }
    return 1;
}
