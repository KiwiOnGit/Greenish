// Purplish Mac app host: runs the usermode emulator (libios-user.a built with IOS_USER_HOST_APP=ON, entry
// ios_user_main) on a background thread; the SwiftUI layer (ui/Sources + MacApp.swift) shows its screen view.
// Port of apprt/ios/main.mm without the iOS-only parts: no JIT handshake (MAP_JIT works on the Mac), no StikDebug,
// no UIApplication. Same C entry points as the iPhone app, so the shared SwiftUI model drives both.
//
// State lives in ~/Library/Application Support/Purplish:
//   ios6-ipsw/       iOS package built from Apple's IPSW (rootfs/, DeviceTree.bin, overlay-base/) and the phone's
//                    kept overlay (overlay/), plus the .erase / .jailbreak / overlay.primed flags
//   ipa-queue/       IPAs picked, not yet handed to iOS
//   purplish.env     KEY=VALUE settings read at launch (the Settings page writes it)
//   run.log          emulator + guest stdout/stderr and app log lines
//   png/             periodic screen PNGs (PURPLISH_PNG_EVERY, default off on the Mac)
//   *.ipsw           an IPSW under its Apple file name here is used instead of downloading it
// Launch environment (or purplish.env):
//   PURPLISH_PKG     dev: boot this ready-made package dir (rootfs/, DeviceTree.bin, overlay-base/) instead of the
//                    IPSW build. Its kept overlay and flags go to App Support/Purplish/dev, never into the package.
//   PURPLISH_IPSW    URL or path of the IPSW to build from
//   PURPLISH_AUTOSTART 1 = boot without waiting for the device pick
//   PURPLISH_GL, PURPLISH_NET, PURPLISH_PERF, PURPLISH_SCRIPT, PURPLISH_PNG_EVERY, PURPLISH_PRIME_S: as on iOS.
#import <AppKit/AppKit.h>
#include <errno.h>
#include <fcntl.h>
#include <filesystem>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "ipsw.h"   // native/ipsw: IPSW -> package
#include "../shared/ipa_server.h"
#include "../shared/store_server.h"   // apprt/shared: backend for the stock App Store app

int ios_user_main(int argc, char** argv);   // native/main.cpp (main renamed), C++ linkage
extern "C" void purplish_button(int b, bool down);          // native/host/display_macapp.mm
extern "C" void purplish_frame_unlit(void);
extern "C" uint64_t purplish_frames_presented(void);
extern "C" bool ios_user_request_reboot(int howto);         // native/main.cpp (--on-reboot warm)

namespace perf {   // native/host/perf.h
extern bool on;
void init();
void note(const char* line);
}

static std::string g_base;   // ~/Library/Application Support/Purplish
static double g_t0;

// Startup state for the SwiftUI layer (polled 4x a second). Same numbers as apprt/ios/main.mm and ui/Sources Phase.
enum { UI_FAILED = -1, UI_STARTING = 0, UI_PREPARING = 2, UI_BOOTING = 3, UI_READY = 5,
       UI_NEED_ROOTFS = 6, UI_INSTALLING = 7, UI_PRIMING = 8, UI_OFF = 9 };
static std::atomic<int> g_ui_phase{UI_STARTING};
static std::atomic<bool> g_start_picked{false};
static std::mutex g_ui_mu;
static std::string g_ui_status;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static std::string env_or(const char* k, const char* d) { const char* v = getenv(k); return v && *v ? v : d; }

static void LOG(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void LOG(const char* fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    fprintf(stderr, "[app %7.2f] %s\n", now_s() - g_t0, buf);
    std::lock_guard<std::mutex> lk(g_ui_mu);
    g_ui_status = buf;
}

extern "C" void purplish_start(void) {
    g_start_picked = true;
    // Report the boot at once: the UI sets .booting itself on the tap, and a poll before the wait loop sees the pick
    // (up to 50 ms) read READY/OFF and dropped the boot logo for a tick (black flash on the 3D phone).
    int ph = UI_READY;
    if (!g_ui_phase.compare_exchange_strong(ph, UI_BOOTING)) { ph = UI_OFF; g_ui_phase.compare_exchange_strong(ph, UI_BOOTING); }
}
extern "C" int purplish_ui_poll(char* buf, size_t n) {
    std::lock_guard<std::mutex> lk(g_ui_mu);
    strlcpy(buf, g_ui_status.c_str(), n);
    return g_ui_phase.load();
}
extern "C" void purplish_open_jit_helper(void) {}   // no JIT helper on the Mac (the UI never shows the JIT phase)
extern "C" const char* purplish_state_dir(void) { return g_base.c_str(); }

// ---- iOS package ----
static bool dev_pkg(void) { return !env_or("PURPLISH_PKG", "").empty(); }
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
// "ios<major>-ipsw" for the OS's first row (iPhone 4): ios6-ipsw, ios7-ipsw; other boards add "-<board>" (as apprt/ios/main.mm).
static std::string pkg_suffix(void) {
    std::string p = profile_name();
    const ipsw::Firmware* fw = ipsw::known_firmware(p);
    return fw && fw != ipsw::known_firmware(p.substr(0, p.find(':'))) ? std::string("-") + fw->board : "";
}
// Package dir of any profile (Settings > Storage lists every installed iOS, not only the picked one).
static std::string pkg_dir_for(const std::string& p) {
    const ipsw::Firmware* fw = ipsw::known_firmware(p);
    std::string suf = fw && fw != ipsw::known_firmware(p.substr(0, p.find(':'))) ? std::string("-") + fw->board : "";
    return g_base + "/ios" + ipsw::package_os_tag(fw) + "-ipsw" + suf;
}
static std::string ipsw_pkg_dir(void) {
    const ipsw::Firmware* fw = ipsw::known_firmware(profile_name());
    return g_base + "/ios" + ipsw::package_os_tag(fw) + "-ipsw" + pkg_suffix();
}
// The package to boot and the dir that holds the phone's overlay and flags (the package itself for the IPSW build).
static std::string boot_pkg_dir(void) { return dev_pkg() ? env_or("PURPLISH_PKG", "") : ipsw_pkg_dir(); }
static std::string state_dir(void) { return dev_pkg() ? g_base + "/dev" : ipsw_pkg_dir(); }

static std::atomic<bool> g_build_requested{false};
static std::atomic<double> g_build_progress{0};
extern "C" void purplish_rootfs_build(void) { g_build_requested = true; }
extern "C" double purplish_rootfs_progress(void) { return g_build_progress.load(); }

// The IPSW to build from: PURPLISH_IPSW (URL or path), else the IPSW under its Apple file name in App Support/Purplish
// or ~/Downloads (no download), else Apple's CDN.
static std::string ipsw_source(const ipsw::Firmware* fw, bool* local) {
    std::string s = env_or("PURPLISH_IPSW", "");
    if (!s.empty()) {
        *local = s.compare(0, 4, "http") != 0;
        return *local && s[0] != '/' ? g_base + "/" + s : s;
    }
    for (std::string d : {g_base, std::string(NSHomeDirectory().UTF8String) + "/Downloads"}) {
        std::string p = d + "/" + fw->filename;
        if (access(p.c_str(), R_OK) == 0) { *local = true; return p; }
    }
    *local = false;
    return fw->url;
}

static bool build_ipsw_package(void) {
    const ipsw::Firmware* fw = ipsw::known_firmware(profile_name());
    if (!fw) { LOG("No IPSW is known for profile %s.", profile_name().c_str()); return false; }
    bool local = false;
    std::string src = ipsw_source(fw, &local);
    std::string pkg = ipsw_pkg_dir();
    std::error_code ec;
    std::filesystem::create_directories(g_base, ec);
    NSNumber* freeb = nil;
    [[NSURL fileURLWithPath:[NSString stringWithUTF8String:g_base.c_str()]] getResourceValue:&freeb
        forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:nil];
    const double need = 3.0e9;
    if (freeb && freeb.doubleValue < need) {
        LOG("Not enough free space: iOS %s needs about %.1f GB, this Mac has %.1f GB free.", fw->version, need / 1e9, freeb.doubleValue / 1e9);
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
    if (NSString* g = [b pathForResource:@"OpenGLES" ofType:@"guest"]) po.gles_override = g.UTF8String;
    else LOG("warning: no guest OpenGLES override in the app (GL off in the guest)");
    // GSCapabilities-<board>.plist (iPhone 5: n41ap) when bundled, else the iPhone 4 one.
    NSString* gsdev = [NSString stringWithFormat:@"GSCapabilities-%s", fw->board];
    if (strcmp(fw->version, "5") < 0 || strcmp(fw->version, "7") >= 0) {}   // iOS 5/6 data (as apprt/ios/main.mm)
    else if (NSString* g = [b pathForResource:gsdev ofType:@"plist"] ?: [b pathForResource:@"GSCapabilities" ofType:@"plist"]) po.gscap_plist = g.UTF8String;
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
    // Keep the Mac awake (no idle sleep) while it downloads and builds.
    id<NSObject> activity = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated | NSActivityIdleSystemSleepDisabled
                                                                         reason:@"Building iOS"];
    g_build_progress = 0;
    g_ui_phase = UI_INSTALLING;
    LOG("Building iOS %s from %s", fw->version, src.c_str());
    ipsw::PackageResult r = ipsw::build_package(po);
    [NSProcessInfo.processInfo endActivity:activity];
    if (!r.ok) { LOG("Could not get iOS %s: %s", fw->version, r.error.c_str()); return false; }
    g_build_progress = 1;
    LOG("iOS %s ready in %.0f s (%llu files, %.0f MB)", fw->version, now_s() - t0, (unsigned long long)r.stats.files, r.stats.bytes / 1e6);
    return true;
}

// Make sure the package exists. Waits for purplish_rootfs_build(); a failed build goes back to waiting (retry).
// A restore finished in this run: its first boot follows at once (no Power On click). Any other boot waits for it.
static bool g_just_restored = false;
static bool ensure_rootfs(void) {   // false: the device changed while waiting (check again)
    if (dev_pkg() || ipsw::package_ready(ipsw_pkg_dir())) return true;
    LOG("iOS %s is not on this Mac yet.", profile_name().c_str() + 3);
    for (;;) {
        g_ui_phase = UI_NEED_ROOTFS;
        g_build_requested = false;
        if (env_or("PURPLISH_AUTOSTART", "0") == "1") g_build_requested = true;
        while (!g_build_requested && !g_profile_changed) usleep(100000);
        if (!g_build_requested) return false;
        g_ui_phase = UI_INSTALLING;
        if (build_ipsw_package()) { g_just_restored = true; return true; }
    }
}

static std::string erase_flag(void) { return state_dir() + "/.erase"; }
static std::string primed_stamp(void) { return state_dir() + "/overlay.primed"; }
static bool needs_prime(void) { return access(primed_stamp().c_str(), F_OK) != 0 || access(erase_flag().c_str(), F_OK) == 0; }
static void touch_file(const std::string& p) { close(open(p.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644)); }

// Optional priming stage (PURPLISH_PRIME_S seconds; default 0 = a new install boots straight to Setup.app).
static void* prime_thread(void*) {
    pthread_setname_np("prime");
    double secs = atof(env_or("PURPLISH_PRIME_S", "0").c_str()), t0 = now_s();
    while (now_s() - t0 < secs) {
        g_build_progress = (now_s() - t0) / secs;
        {
            std::lock_guard<std::mutex> lk(g_ui_mu);
            char b[96];
            snprintf(b, sizeof b, "First boot: setting up iOS (%.0f s left)", secs - (now_s() - t0));
            g_ui_status = b;
        }
        usleep(500000);
    }
    touch_file(primed_stamp());
    g_build_progress = 1;
    purplish_button(0, true); usleep(120000); purplish_button(0, false);   // wake the display (Setup.app dims it)
    g_ui_phase = UI_BOOTING;
    LOG("First boot done after %.0f s: iOS is ready", now_s() - t0);
    return nullptr;
}

static std::string g_boot_pkg, g_boot_ov;
static std::mutex g_erase_mu;
static void erase_overlay_now(void);
static void jailbreak_overlay_now(void);
static void safemode_overlay_now(void);

// Erase iPhone (UI). Never boots iOS. Returns 1 = iOS is being powered off (erased while off), 0 = not running.
extern "C" int purplish_erase_ios(void) {
    std::error_code ec;
    std::filesystem::create_directories(state_dir(), ec);
    touch_file(erase_flag());
    int ph = g_ui_phase.load();
    if (g_boot_ov.empty()) { LOG("iPhone will be erased at the next start"); return 0; }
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


// Erase Device (UI): deletes the downloaded iOS package, so the device asks to download it again. Running: iOS powers
// off first (the reboot hook wipes it). Off, ready or waiting: wiped now. Not while installing.
static std::atomic<bool> g_wipe_rootfs{false};
static void wipe_rootfs_now(void);
extern "C" int purplish_erase_device(void) {
    int ph = g_ui_phase.load();
    if (dev_pkg()) return 0;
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

// ---- IPA installs (guest installd via apprt/ios/guest helpers, as on the iPhone) ----
static std::mutex g_ipa_mu;
static std::string g_overlay;
static const char* const kIpaMedia = "/private/var/mobile/Media/Purplish";
static std::string ipa_queue_dir(void) { return g_base + "/ipa-queue"; }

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
    NSString* dylib = [NSBundle.mainBundle pathForResource:@"appcompat" ofType:@"guest"];
    if (!dylib) { LOG("no appcompat.dylib in this build: app fixes are off"); return; }
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(ov + "/usr/lib/purplish", ec);
    if (!fs::copy_file(dylib.UTF8String, ov + "/usr/lib/purplish/appcompat.dylib", fs::copy_options::overwrite_existing, ec)) {
        LOG("appcompat: seed failed (%s)", ec.message().c_str());
        return;
    }
    set_app_compat_env(true);
}

static bool seed_app_installer(const std::string& pkg, const std::string& ov) {
    // The per-app fixes are iOS 6 only (apprt/ios/guest/appcompat.c), as on the iPhone.
    set_app_compat_env(false);
    if (const ipsw::Firmware* f6 = ipsw::known_firmware(profile_name()); f6 && f6->version[0] == '6' && f6->version[1] == '.')
        seed_app_compat(ov);
    if (NSString* gui = [NSBundle.mainBundle pathForResource:@"greenish_ui" ofType:@"guest"]) {
        std::error_code gec;
        std::filesystem::create_directories(ov + "/usr/lib/greenish", gec);
        if (std::filesystem::copy_file(gui.UTF8String, ov + "/usr/lib/greenish/greenish_ui.dylib",
                                       std::filesystem::copy_options::overwrite_existing, gec))
            chmod((ov + "/usr/lib/greenish/greenish_ui.dylib").c_str(), 0755);
    }
    NSBundle* b = NSBundle.mainBundle;
    // iPhone OS 1/2 (armv6): the armv6 builds (apprt/ios/guest/armv6fix.py).
    const ipsw::Firmware* fw = ipsw::known_firmware(profile_name());
    bool v6 = fw && (fw->version[0] == '1' || fw->version[0] == '2') && fw->version[1] == '.';
    NSString* inst = [b pathForResource:(v6 ? @"appinstalld-armv6" : @"appinstalld") ofType:@"guest"];
    NSString* wrap = [b pathForResource:(v6 ? @"syslogd-wrap-armv6" : @"syslogd-wrap") ofType:@"guest"];
    if (!inst || !wrap) { LOG("no IPA installer in this build: app installs are off"); return false; }
    std::string real = ov + "/usr/sbin/syslogd.real", rootsl = pkg + "/rootfs/usr/sbin/syslogd";
    std::error_code ec;
    namespace fs = std::filesystem;
    fs::create_directories(ov + "/usr/sbin", ec);
    fs::create_directories(ov + "/usr/local/bin", ec);
    if (access(real.c_str(), F_OK) != 0 && !fs::copy_file(rootsl, real, ec)) {
        LOG("IPA installer: cannot copy %s (%s)", rootsl.c_str(), ec.message().c_str());
        return false;
    }
    bool ok = fs::copy_file(inst.UTF8String, ov + "/usr/local/bin/appinstalld", fs::copy_options::overwrite_existing, ec) &&
              fs::copy_file(wrap.UTF8String, ov + "/usr/sbin/syslogd", fs::copy_options::overwrite_existing, ec);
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
    std::string store_dir = g_base + "/Store";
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

// Stale daemon sockets and pid files from the last run in a kept overlay.
static void clean_overlay(const std::string& ov) {
    std::error_code ec;
    namespace fs = std::filesystem;
    std::vector<fs::path> drop;
    for (auto it = fs::recursive_directory_iterator(ov + "/private/var", fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->symlink_status(ec).type() == fs::file_type::socket) drop.push_back(it->path());
    }
    ec.clear();
    for (auto it = fs::directory_iterator(ov + "/private/var/run", ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        if (it->path().extension() == ".pid") drop.push_back(it->path());
    for (auto& p : drop) fs::remove(p, ec);
    if (!drop.empty()) LOG("overlay: removed %zu stale sockets/pid files", drop.size());
}

// Package and kept overlay to boot. The overlay is the phone's /var etc., kept across launches like a real iPhone;
// made from overlay-base when missing or after Erase iPhone.
static bool prepare_package(std::string& pkg, std::string& ovp) {
    NSFileManager* fm = NSFileManager.defaultManager;
    pkg = boot_pkg_dir();
    if (dev_pkg()) {
        struct stat st;
        if (stat((pkg + "/rootfs/sbin/launchd").c_str(), &st) != 0 || stat((pkg + "/DeviceTree.bin").c_str(), &st) != 0 ||
            stat((pkg + "/overlay-base").c_str(), &st) != 0) {
            LOG("PURPLISH_PKG %s needs rootfs/, DeviceTree.bin and overlay-base/", pkg.c_str());
            return false;
        }
    } else if (!ipsw::package_ready(pkg)) {
        LOG("iOS package missing at %s", pkg.c_str());
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(state_dir(), ec);
    ovp = state_dir() + "/overlay";
    NSString* ov = [NSString stringWithUTF8String:ovp.c_str()];
    if (access(erase_flag().c_str(), F_OK) == 0) {
        [fm removeItemAtPath:ov error:nil];
        unlink(primed_stamp().c_str());
        unlink(erase_flag().c_str());
        LOG("erased: fresh iOS install");
    }
    std::string oerr;   // iOS 7.0.x launchd overrides, also for overlays/packages made before they existed
    if ([fm fileExistsAtPath:ov]) {
        clean_overlay(ovp);
        if (!ipsw::launchd_overrides(pkg + "/rootfs", ovp, &oerr)) LOG("overlay: %s", oerr.c_str());
        return true;
    }
    unlink(primed_stamp().c_str());
    double t = now_s();
    NSError* err = nil;
    NSString* base = [[NSString stringWithUTF8String:pkg.c_str()] stringByAppendingPathComponent:@"overlay-base"];
    base = base.stringByResolvingSymlinksInPath;
    if (![fm copyItemAtPath:base toPath:ov error:&err]) {
        LOG("overlay copy failed: %s", err.localizedDescription.UTF8String);
        return false;
    }
    LOG("new iPhone overlay in %.1f s (first boot: Setup.app)", now_s() - t);
    if (!ipsw::launchd_overrides(pkg + "/rootfs", ovp, &oerr)) LOG("overlay: %s", oerr.c_str());
    return true;
}

// Another device picked while iOS is off: this run's iOS is gone (every task ended, guest memory freed), so a fresh
// run for the new device starts on its own thread from emu_thread() (its package, Restore iOS if missing, then
// Power On), and this thread, the old run's last one, stays parked. The JIT pool and the screen view carry over.
static void* emu_thread(void*);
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
    pthread_create(&th, &at, emu_thread, nullptr);
    pthread_attr_destroy(&at);
    for (;;) pause();
}

// ---- Power off / restart inside the app (ios-user --on-reboot warm) ----
extern "C" int ios_user_reboot_hook(int howto) {
    bool halt = (howto & 8) != 0;
    LOG(halt ? "iOS is off" : "iOS is restarting");
    purplish_frame_unlit();
    erase_overlay_now();
    if (halt) {
        g_start_picked = false;
        unfix_profile();   // off: the UI may pick another device
        if (g_wipe_rootfs.exchange(false)) wipe_rootfs_now();   // Erase Device: the loop below restarts the run, asking for iOS again
        g_ui_phase = UI_OFF;
        // PURPLISH_AUTOSTART=1 (tests): the device is picked again after 5 s, as a click on it would.
        if (env_or("PURPLISH_AUTOSTART", "0") == "1") std::thread([] {
            sleep(5);
            // PURPLISH_SWITCH_TO (tests, once): pick that device instead, as the picker would.
            static bool used = false;
            std::string to = env_or("PURPLISH_SWITCH_TO", "");
            if (!used && !to.empty() && purplish_set_profile(to.c_str())) { used = true; return; }
            g_start_picked = true;
        }).detach();
        for (;;) {
            while (!g_start_picked && !g_profile_changed) usleep(50000);
            if (g_profile_changed) switch_device();
            if (fix_profile()) break;
        }
        LOG("Starting iOS again");
    }
    erase_overlay_now();
    jailbreak_overlay_now();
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

static void wipe_rootfs_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    { std::lock_guard<std::mutex> lk(g_ipa_mu); g_overlay.clear(); }
    [[NSFileManager defaultManager] removeItemAtPath:[NSString stringWithUTF8String:ipsw_pkg_dir().c_str()] error:nil];
    LOG("Erase Device: iOS %s deleted", profile_name().c_str());
    g_profile_changed = true;
}

static void erase_overlay_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    if (g_boot_ov.empty() || access(erase_flag().c_str(), F_OK) != 0) return;
    double t = now_s();
    { std::lock_guard<std::mutex> lk(g_ipa_mu); g_overlay.clear(); }
    NSFileManager* fm = NSFileManager.defaultManager;
    NSString* ov = [NSString stringWithUTF8String:g_boot_ov.c_str()];
    NSString* base = [[NSString stringWithUTF8String:g_boot_pkg.c_str()] stringByAppendingPathComponent:@"overlay-base"];
    [fm removeItemAtPath:ov error:nil];
    NSError* err = nil;
    if (![fm copyItemAtPath:base.stringByResolvingSymlinksInPath toPath:ov error:&err]) {
        LOG("erase: overlay copy failed: %s", err.localizedDescription.UTF8String);
        mkdir(g_boot_ov.c_str(), 0755);
    }
    unlink(erase_flag().c_str());
    touch_file(primed_stamp());
    LOG("erased in %.1f s: fresh iOS install (Setup.app)", now_s() - t);
}

// ---- Jailbreak (Settings > Jailbreak; native/ipsw/jailbreak.cpp) ----
enum { JB_FAILED = -1, JB_NONE = 0, JB_DOWNLOADING = 1, JB_PENDING = 2, JB_INSTALLING = 3, JB_DONE = 4 };
static std::atomic<int> g_jb_state{JB_NONE};
static std::atomic<double> g_jb_progress{0};
static std::mutex g_jb_mu;
static std::string g_jb_error;
static std::string jailbreak_flag(void) { return state_dir() + "/.jailbreak"; }
static std::string bootstrap_path(void) { return g_base + "/cydia-bootstrap.tar.gz"; }
static void jb_fail(const std::string& e) {
    { std::lock_guard<std::mutex> lk(g_jb_mu); g_jb_error = e; }
    g_jb_state = JB_FAILED;
    LOG("Jailbreak failed: %s", e.c_str());
}

static void jailbreak_overlay_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    if (!g_boot_ov.empty()) ipsw::repair_setuid_marks(bootstrap_path(), g_boot_ov);
    if (g_boot_ov.empty() || access(jailbreak_flag().c_str(), F_OK) != 0) return;
    g_jb_state = JB_INSTALLING;
    double t = now_s();
    ipsw::JailbreakOptions o;
    o.tarball = bootstrap_path(); o.rootfs = g_boot_pkg + "/rootfs"; o.overlay = g_boot_ov;
    o.progress = [](uint64_t d, uint64_t n) { g_jb_progress = n ? (double)d / n : 0; };
    auto r = ipsw::install_bootstrap(o);
    unlink(jailbreak_flag().c_str());
    if (!r.ok) { jb_fail(r.error); return; }
    g_jb_state = JB_DONE;
    LOG("Jailbroken in %.1f s: %llu files", now_s() - t, (unsigned long long)r.files);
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
        std::filesystem::create_directories(state_dir(), ec);
        if (!ipsw::fetch_bootstrap(ipsw::cydia_bootstrap_ios6(), env_or("PURPLISH_BOOTSTRAP", ""), dst,
                                   [](uint64_t d, uint64_t n) { g_jb_progress = n ? (double)d / n : 0; return true; }, &err)) {
            jb_fail(err);
            return;
        }
        touch_file(jailbreak_flag());
        g_jb_state = JB_PENDING;
        int ph = g_ui_phase.load();
        if (g_boot_ov.empty()) { LOG("Jailbreak: Cydia is installed when iOS starts"); return; }
        if (ph == UI_OFF) { jailbreak_overlay_now(); return; }
        if ((ph == UI_BOOTING || ph == UI_PRIMING) && ios_user_request_reboot(0)) LOG("Jailbreak: restarting iOS to install Cydia");
        else LOG("Jailbreak: Cydia is installed when iOS next starts");
    }).detach();
}

extern "C" int purplish_jailbreak_poll(double* progress, char* buf, size_t n) {
    buf[0] = 0;
    *progress = g_jb_progress.load();
    int s = g_jb_state.load();
    if (s == JB_FAILED) {
        std::lock_guard<std::mutex> lk(g_jb_mu);
        strlcpy(buf, g_jb_error.c_str(), n);
    } else if (s == JB_NONE || s == JB_DONE) {
        if (access(jailbreak_flag().c_str(), F_OK) == 0) return JB_PENDING;
        bool jb = access(erase_flag().c_str(), F_OK) != 0 && ipsw::overlay_jailbroken(state_dir() + "/overlay");
        int was = s;
        s = jb ? JB_DONE : JB_NONE;
        g_jb_state.compare_exchange_strong(was, s);
    }
    return s;
}

// ---- Safe Mode (Settings > Restart in Safe Mode, jailbroken only) ----
// Substrate's own crash marker (ipsw::queue_substrate_safe_mode), written into the overlay while iOS is down like
// the jailbreak (flag .safemode): now if iOS is off, else iOS restarts for it, else at the next start. SpringBoard then
// starts without tweaks, so a tweak that breaks it (without crashing it) can be removed in Cydia.
static std::string safemode_flag(void) { return state_dir() + "/.safemode"; }
static void safemode_overlay_now(void) {
    std::lock_guard<std::mutex> elk(g_erase_mu);
    if (g_boot_ov.empty() || access(safemode_flag().c_str(), F_OK) != 0) return;
    if (ipsw::queue_substrate_safe_mode(g_boot_ov)) LOG("Safe Mode: SpringBoard starts without tweaks");
    else LOG("Safe Mode: could not write the Substrate marker in %s", g_boot_ov.c_str());
    unlink(safemode_flag().c_str());
}

extern "C" void purplish_safe_mode(void) {
    touch_file(safemode_flag());
    int ph = g_ui_phase.load();
    if (g_boot_ov.empty()) { LOG("Safe Mode: applied when iOS starts"); return; }
    if (ph == UI_OFF) { safemode_overlay_now(); return; }
    if ((ph == UI_BOOTING || ph == UI_PRIMING) && ios_user_request_reboot(0)) LOG("Safe Mode: restarting iOS");
    else LOG("Safe Mode: applied when iOS next starts");
}

extern "C" bool purplish_safe_mode_pending(void) { return access(safemode_flag().c_str(), F_OK) == 0; }

// ---- Precompiled system code (native/cpu/jit_pcache.cpp), device section of Settings (as apprt/ios/main.mm) ----
namespace cpu { bool jit_pcache_recording(); void jit_pcache_discard(); }
static const bool g_pcache_user_env = getenv("IOSUSER_JIT_PCACHE") != nullptr;   // set by hand: left alone
static std::atomic<int> g_pcache_on{-1};   // -1 = from purplish.env at launch
static bool pcache_enabled() {
    int v = g_pcache_on.load();
    return v >= 0 ? v != 0 : env_or("PURPLISH_PCACHE", "0") != "0";
}
// Applies at the next iOS start (the UI also saves it to purplish.env for later launches).
extern "C" void purplish_pcache_set_enabled(bool on) { g_pcache_on = on ? 1 : 0; LOG("Precompiled system code: %s from the next start", on ? "on" : "off"); }
// Bytes on disk for the current device's package (the finished file, or the recording so far); state: 0 none,
// 1 ready, 2 recording now.
extern "C" int64_t purplish_pcache_info(int* state) {
    struct stat st{};
    const std::string pc = boot_pkg_dir() + "/jit.pcache";
    if (cpu::jit_pcache_recording() && stat((pc + ".tmp").c_str(), &st) == 0) { *state = 2; return st.st_size; }
    if (stat(pc.c_str(), &st) == 0) { *state = 1; return st.st_size; }
    *state = 0;
    return 0;
}
// Deletes it; a recording in progress stops. The next start records it again (if on).
extern "C" void purplish_pcache_reset(void) {
    if (g_boot_pkg == boot_pkg_dir()) cpu::jit_pcache_discard();
    const std::string pc = boot_pkg_dir() + "/jit.pcache";
    unlink(pc.c_str());
    unlink((pc + ".tmp").c_str());
    LOG("Precompiled system code deleted; the next start records it again");
}

extern "C" void purplish_on_first_frame(void) { LOG("first frame"); }   // display_macapp.mm hook

// Fatal end of the run (native/main.cpp finish, JIT cache exhausted): show it, keep the app open for Share Log
// (as apprt/ios/main.mm), instead of the app just vanishing.
extern "C" bool ios_user_fatal_ui(void) { return true; }
extern "C" void ios_user_fatal_hook(int code, const char* why) {
    g_ui_phase = UI_FAILED;
    LOG("iOS stopped: %s (code %d). Share Log from Settings, then quit Purplish and open it again.", why, code);
    for (;;) pause();
}

// ---- emulator thread ----
static void* emu_thread(void*) {
    pthread_setname_np("emu main");
    // Until the device is picked: the UI may switch devices (purplish_set_profile), each with its own package.
    bool prime;
    for (;;) {
        g_profile_changed = false;
        g_just_restored = false;
        if (!ensure_rootfs()) continue;
        prime = needs_prime();
        // Only a restore that just finished boots without the click (not an unprimed package or a queued erase).
        if (!g_just_restored && env_or("PURPLISH_SCRIPT", "").empty() && env_or("PURPLISH_AUTOSTART", "0") != "1") {
            g_ui_phase = UI_READY;
            LOG("Ready: pick the device to start iOS");
            while (!g_start_picked && !g_profile_changed) usleep(50000);
        }
        if (fix_profile()) break;
        g_start_picked = false;   // a click for the old device does not boot the new one
    }
    g_ui_phase = UI_BOOTING;
    std::string pkg, ovp;
    if (!prepare_package(pkg, ovp)) { g_ui_phase = UI_FAILED; return nullptr; }
    g_boot_pkg = pkg; g_boot_ov = ovp;
    // Precompiled system code: the first boot records it into the package dir, later boots use it (off unless
    // Settings turns it on; PURPLISH_PCACHE, read again at every boot).
    if (!g_pcache_user_env) {
        if (pcache_enabled()) {
            const std::string pc = pkg + "/jit.pcache";
            setenv("IOSUSER_JIT_PCACHE", pc.c_str(), 1);
            LOG("Precompiled system code: %s", access(pc.c_str(), R_OK) == 0 ? "present (used if made by this build)" : "none yet (this boot records it)");
        } else {
            unsetenv("IOSUSER_JIT_PCACHE");
        }
    }
    jailbreak_overlay_now();
    safemode_overlay_now();
    if (seed_app_installer(pkg, ovp)) {
        std::lock_guard<std::mutex> lk(g_ipa_mu);
        g_overlay = ovp;
        drop_ipa_leftovers_locked(g_overlay);
    }
    std::vector<std::string> args = {"ios-user", "--root", pkg + "/rootfs", "--overlay", ovp, "--devicetree", pkg + "/DeviceTree.bin",
        "--profile", profile_name(), "--net", env_or("PURPLISH_NET", "on"),
        "--gl", env_or("PURPLISH_GL", [] { const ipsw::Firmware* fw = ipsw::known_firmware(profile_name()); return fw && (fw->version[0] == '1' || fw->version[0] == '2') && fw->version[1] == '.' ? "off" : "on"; }()),   // iPhone OS 1.x/2.x: no GL override
        "--on-reboot", "warm"};
    if (std::string every = env_or("PURPLISH_PNG_EVERY", ""); !every.empty()) {
        std::string png = env_or("PURPLISH_PNG_DIR", (g_base + "/png").c_str());
        std::error_code ec;
        std::filesystem::create_directories(png, ec);
        args.insert(args.end(), {"--png-dir", png, "--png-every", every});
    }
    if (std::string script = env_or("PURPLISH_SCRIPT", ""); !script.empty()) {
        args.push_back("--script");
        args.push_back(script[0] == '/' ? script : g_base + "/" + script);
    }
    args.push_back("/sbin/launchd");
    if (prime && atof(env_or("PURPLISH_PRIME_S", "0").c_str()) <= 0) {
        touch_file(primed_stamp());   // new install: straight to Setup.app
    } else if (prime) {
        g_build_progress = 0;
        g_ui_phase = UI_PRIMING;
        pthread_t pt;
        pthread_create(&pt, nullptr, prime_thread, nullptr);
        pthread_detach(pt);
    }
    std::string line;
    for (auto& a : args) line += a + " ";
    LOG("ios_user_main %s", line.c_str());
    std::vector<char*> av;
    for (auto& a : args) av.push_back((char*)a.c_str());
    av.push_back(nullptr);
    int rc = ios_user_main((int)args.size(), av.data());   // usually _exit()s at guest exit
    g_ui_phase = UI_FAILED;
    LOG("iOS stopped (ios_user_main returned %d). Quit Purplish and open it again.", rc);
    return nullptr;
}

// Called once by the SwiftUI app at launch (MacApp.swift), on the main thread.
extern "C" void purplish_host_launch(void) {
    static bool once;
    if (once) return;
    once = true;
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); g_t0 = t.tv_sec + t.tv_nsec / 1e9;
    NSString* as = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
    g_base = std::string(as.UTF8String) + "/Purplish";
    std::error_code ec;
    std::filesystem::create_directories(g_base, ec);
    // purplish.env first: it may say where the log goes (PURPLISH_LOG=- keeps the terminal's stderr).
    std::vector<std::string> envlines;
    if (FILE* f = fopen((g_base + "/purplish.env").c_str(), "r")) {
        char ln[512];
        while (fgets(ln, sizeof ln, f)) {
            ln[strcspn(ln, "\r\n")] = 0;
            char* eq = strchr(ln, '=');
            if (ln[0] == '#' || !eq || eq == ln) continue;
            *eq = 0;
            if (!getenv(ln)) setenv(ln, eq + 1, 1);   // launch env wins (tests)
            envlines.push_back(std::string(ln) + "=" + (eq + 1));
        }
        fclose(f);
    }
    if (env_or("PURPLISH_LOG", "") != "-") {
        // Keep the last run's log (Share Log sends run.prev.log too, as on the iPhone): after a crash, reopen and share.
        rename((g_base + "/run.log").c_str(), (g_base + "/run.prev.log").c_str());
        int fd = open((g_base + "/run.log").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    LOG("launched, pid %d, state %s", getpid(), g_base.c_str());
    for (auto& l : envlines) LOG("env %s (purplish.env)", l.c_str());
    if (const char* pe = getenv("PURPLISH_PERF"); pe && atoi(pe) != 0 && !getenv("IOSUSER_PERF")) {
        setenv("IOSUSER_PERF", "1", 1);
        setenv("IOSUSER_PERF_LOG", (g_base + "/perf.log").c_str(), 1);
    }
    perf::init();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&at, QOS_CLASS_USER_INITIATED, 0);
    pthread_attr_setstacksize(&at, 16u << 20);
    pthread_t th;
    pthread_create(&th, &at, emu_thread, nullptr);
    pthread_attr_destroy(&at);
}

// ---- Settings > Storage (as apprt/ios/main.mm) ----
// Deletes a tree the guest wrote (uchg flags and read-only folders would stop a plain remove half way).
static void storage_remove_tree(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(path, ec))) return;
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
}
extern "C" bool purplish_package_dir(const char* profile, char* buf, int n) {
    if (!profile || !ipsw::known_firmware(profile) || n <= 0) return false;
    snprintf(buf, (size_t)n, "%s", pkg_dir_for(profile).c_str());
    return true;
}
// Another device's / version's iOS only (the picked one goes through purplish_erase_device / _ios). 1 = done.
extern "C" int purplish_delete_package(const char* profile, bool user_only) {
    if (!profile || !ipsw::known_firmware(profile)) return 0;
    std::string dir = pkg_dir_for(profile);
    if (dir == ipsw_pkg_dir() || dir == boot_pkg_dir()) return 0;
    if (user_only) {
        storage_remove_tree(dir + "/overlay");
        unlink((dir + "/overlay.primed").c_str());
        unlink((dir + "/.erase").c_str());
        unlink((dir + "/.jailbreak").c_str());
        unlink((dir + "/.safemode").c_str());
        LOG("Storage: user data of %s erased", profile);
    } else {
        storage_remove_tree(dir);
        LOG("Storage: %s deleted", profile);
    }
    return 1;
}
