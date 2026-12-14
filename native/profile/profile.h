// Version and device profiles: everything that differs between iOS builds and between devices.
//
// A run uses one OS profile (keyed by the rootfs's ProductBuildVersion) and one device profile
// (keyed by the DeviceTree root `compatible`, e.g. "N90AP"). Both are picked at startup by
// profile::select() (auto-detect, or `--profile <os>[:<device>]`) before anything else reads them;
// the rest of the program reads profile::os() / profile::dev() and never tests version numbers.
//
// Adding an iOS version: add an Os row in profile.cpp (copy the closest one and change the deltas),
// plus its syscall delta (kern/syscalls_*.cpp) if numbers moved. Adding a device: add a Device row.
// See profile/README.md.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace kern { struct SyscallTable; }

namespace profile {

struct Device {
    const char* id;              // short name for --profile (n90ap)
    const char* compatible;      // DeviceTree root `compatible` first string (N90AP)
    const char* hw_machine;      // sysctl hw.machine (iPhone3,1)
    const char* hw_model;        // sysctl hw.model, IOPlatformExpertDevice name (N90AP)
    const char* dev_model;       // hw.model shown to lockdownd only (activation shim, ends in DEV)
    const char* model_number;    // DT model-number (iBoot fills it from syscfg; zero in the image)
    const char* region_info;     // DT region-info
    const char* platform_name;   // DT platform-name (s5l8930x)
    const char* kernel_config;   // tail of kern.version (RELEASE_ARM_S5L8930X)
    uint32_t screen_w, screen_h; // framebuffer pixels (portrait)
    uint32_t physmem_mb;         // hw.physmem / hw.memsize
    uint32_t l2_cache;           // hw.l2cachesize
    const char* pmu_power_source;// IOPMPowerSource class (AppleD1815PMUPowerSource)
    uint32_t battery_design_mah; // DesignCapacity
    const char* clcd_class;      // most-derived display controller class above AppleCLCD (3GS: AppleM2CLCD;
                                 // iOS 3 QuartzCore looks displays up by it), or nullptr
    // Fields below have defaults (the iPhone 4 / A4 values), so rows that stop above stay valid.
    const char* cache_arch = "armv7";          // dyld_shared_cache_<arch> (A6: armv7s)
    uint32_t cpu_subtype = 9;                  // CPU_SUBTYPE_ARM_V7 (A6: 11, CPU_SUBTYPE_ARM_V7S); also the fat slice to prefer
    uint32_t cpu_family = 0x0f8fbc06;          // hw.cpufamily: CPUFAMILY_ARM_13 (Cortex-A8; A6: CPUFAMILY_ARM_SWIFT)
    int64_t cpu_hz = 0;                        // hw.cpufrequency (0 = from hw_machine, kern/sysctl.cpp cpu_hz)
    const char* audio_class = "AppleCS42L61Audio";   // IOAudio2Device codec service (audio/)
    const char* vxd_class = "AppleVXD375";     // video decoder service, media/vxd.cpp (AppleVXD375 or AppleVXD390), or nullptr
    const char* audio_extra = nullptr;         // more IOAudio2Devices, "Class:UID[:scope=id/id...]... ..." (';' between
                                               // entries instead of ' ' when a UID has spaces): UID plus
                                               // DataSource selector lists per scope (N41 VirtualAudio looks up "Speaker"
                                               // (amp), "Voice", "Reference" by UID; see audio/audio.cpp), or nullptr
    uint32_t ncpu = 1;                         // CPU cores the guest sees (hw.ncpu, commpage, host_info; A6: 2). Guest
                                               // threads run in parallel on host threads either way.
    const char* audio_uid = "Codec";          // device name / UID of the audio_class device (iPhone OS 1.x MeCCA
                                               // looks up "WM8758 Output Device audio0"; later releases use "Codec")
    bool abm_baseband = false;                 // CommCenter uses AppleBasebandManager (iPhone 5): iOS 7+ gets an
                                               // AppleBaseband IOKit entry (main.cpp), or CommCenter asserts
    const char* audio_codec_dsrc = nullptr;    // DataSource selectors on the audio_class device itself, "scope=id/id..."
                                               // (space separated; same syntax as audio_extra's), or nullptr: the built-in
                                               // mics from the DT audio-codec mic*-intmic keys. iOS 4+ only (audio.cpp):
                                               // without an input DataSource mediaserverd reports no audio input device
                                               // and SpringBoard never opens Voice Control or Siri on a Home hold.
    bool arm64 = false;                        // 64-bit device (A7+): launchd and the system run arm64 (A64 JIT,
                                               // 64-bit ABI, kern/abi64.cpp); 32-bit apps still use the A32 path
    bool audio_codec_records = false;          // I/O on the audio_class device is a recording (host microphone):
                                               // N41, where output goes through the Speaker amp. Elsewhere the codec
                                               // also plays, so its mics are only published (audio_codec_dsrc).
    bool touch_id = false;                     // Touch ID home button (iPhone 5s): Mesa sensor + SEP stand-in (bio/mesa.cpp)
    uint32_t display_scale = 0;                // DT chosen/display-scale iBoot fills (0 = 2 for 640+ wide screens, else 1;
                                               // the iPad mini is 768 wide at scale 1)
    uint32_t dot_pitch = 0;                    // DT arm-io/clcd/dot-pitch (ppi) iBoot fills; 0 = leave the image's value
                                               // (iPad mini 163: MobileGestalt main-screen-pitch picks UIKit's 163r keyboard sizes)
};

struct Os {
    const char* id;              // short name for --profile (ios6.1.3)
    const char* build;           // ProductBuildVersion (10B329), also kern.osversion
    const char* version;         // ProductVersion (6.1.3)
    const char* osrelease;       // kern.osrelease (13.0.0)
    int osrevision;              // kern.osrevision
    const char* xnu;             // root:xnu-... part of kern.version
    const kern::SyscallTable& (*table)();   // BSD syscall table (base + per-version delta)
    // Shared cache patch sites (kern/kernel.cpp patch_swp): expected counts, so a new build whose
    // libSystem does not match the byte patterns is reported (0 = none expected).
    int swp_sites, spin_unlock_sites, membarrier_sites;
    bool seed_thermal;           // notify.conf thermal thresholds (main.cpp)
    bool keystore;               // AppleKeyStore service (data protection, iOS 4+)
    uint64_t root_disk_bytes;    // fake /dev/disk0s1 size (the rootfs image's volume size)
    bool touch_points;           // digitizer X/Y in screen points (SpringBoard 3.x), not normalized 0..1 (4.x)
    bool wifi_known_network;     // seed the Wi-Fi network as known (3.x WiFiManager autojoins only known networks)
    uint32_t comm_base = 0x40000000;   // ARM commpage address (iOS 3/4: 0x40000000; iOS 6: 0xffff1000)
    bool gfx_v6 = false;               // iOS 6 IOSurface client info block and 216-byte IOMobileFramebuffer swap block (gfx/)
    bool hid_v6 = false;               // iOS 6 serialized IOHIDEvent layout (16-byte header, 0x20-byte event base; hid/)
    bool audio_v6 = false;             // iOS 6 IOAudio2Device for mediaserverd (audio/)
    // SpringBoard's shown battery % for each IOPMPowerSource CurrentCapacity 0..100 (101 entries; measured
    // from the status bar), unplugged and charging. set_host_battery inverts them so the guest shows the
    // host's %. Null: shown = CurrentCapacity.
    const uint8_t* battery_shown_unplugged = nullptr;
    const uint8_t* battery_shown_charging = nullptr;
    // Main thread stack top, also sysctl kern.usrstack (just below dyld's __TEXT: iOS 6 dyld at 0x2fe00000;
    // iOS 7 dyld at 0x2be00000, and its 194 MB shared cache covers 0x2c000000-0x38266000).
    uint32_t usrstack = 0x2fe00000;
    // mach_port_get_context / set_context carry a 32-bit context (iOS 5 libsystem: mach_port_context_t is
    // vm_offset_t; its libxpc calls them for every connection). Others: 64-bit.
    bool port_context32 = false;
    // IOKit MIG without io_connect_method_var_output (xnu-1878): 2872/2873 are io_service_get_matching_service(_ool).
    bool iokit_no_var_output = false;
    // AppleCLCD publishes swap_notify_trace (iOS 5 IOMobileFramebufferOpen CFReleases it unchecked).
    bool mfb_swap_notify_trace = false;
    // 64-bit MIG layouts (mach_vm_* addresses/sizes, io_connect_method OOL fields) although the commpage is
    // still at 0x40000000 (iOS 5, xnu-1878). Read through profile::mig64().
    bool mig64 = false;
    // With gfx_v6: the iOS 5 IOSurface client info block (gfx/surface.cpp fillInfo).
    bool surface_info_v5 = false;
    // io_connect_method in the iOS 6 field order (inband output count before scalar output count, inband output
    // first in the reply) with 32-bit OOL fields (xnu-1735, iOS 4.3). Implied by mig64().
    bool iokit_inband_first = false;
    // The 216-byte iOS 6 IOMobileFramebuffer swap block without gfx_v6's IOSurface info block (iOS 4.3: 8L1
    // IOSurfaceClient getters read the iOS 4 block, IOMobileFramebuffer sends 216 bytes).
    bool mfb_swap_v6 = false;
    // One CPU: a thread made by bsdthread_create runs before its creator goes on, until it first blocks, yields or
    // exits (at most one 10 ms quantum). On the A4 the new thread is queued ahead of the creator, which wakes from
    // its next Mach IPC behind it. iOS 4.0 Celestial (FigRecorderServerStart) reads the run loop its new thread
    // stores without waiting (fixed in 4.2.1); with host threads in parallel mediaserverd reads NULL and halts.
    bool new_thread_first = false;
};

struct Profile {
    const Os* os = nullptr;
    const Device* dev = nullptr;
    uint64_t root_disk_bytes = 0;   // os->root_disk_bytes, else the mounted rootfs volume's size
    std::string name() const;    // "ios6.1.3:n90ap"
};

// Picks the profile: `spec` ("" = auto, "<os>", "<os>:<device>", ":<device>"; each part may be an
// id or a build / compatible string), else the rootfs's SystemVersion.plist and the DeviceTree root
// `compatible`. Unknown builds fall back to the newest OS row with a warning. Returns false (and
// prints why) only when `spec` names something that does not exist.
bool select(const std::string& spec, const std::string& root, const std::string& devicetree);
const Profile& current();
inline const Os& os() { return *current().os; }
inline const Device& dev() { return *current().dev; }
// iPhone OS 1.x or 2.x: armv6, no dyld shared cache, the 1.x CoreSurface protocol (gfx v1), no GL override.
inline bool pre3() { const char* v = os().version; return (v[0] == '1' || v[0] == '2') && v[1] == '.'; }
// iOS 8 or later (xnu-2782+): Mach message vouchers, ...
inline bool ios8plus() { const char* v = os().version; return v[0] >= '8' && v[0] <= '9' ? v[1] == '.' : v[0] == '1' && v[1] >= '0' && v[1] <= '9'; }
// iPhone OS 1.x-3.x: VideoToolbox loads decoders from /System/Library/VideoDecoders (media/guest plugin + PurplishVideoDecoder).
inline bool vt_plugins() { const char* v = os().version; return v[0] >= '1' && v[0] <= '3' && v[1] == '.'; }
// iOS 6.1.3 on the iPhone 4, 4S and 5, plus iOS 8.0 on the iPhone 5s (Greenish): guest camera capture plugin.
inline bool camera_plugin() {
    if (ios8plus() && !strcmp(dev().id, "n51ap")) return true;
    return os().version[0] == '6' && os().version[1] == '.' &&
           (!strcmp(dev().id, "n90ap") || !strcmp(dev().id, "n41ap") || !strcmp(dev().id, "n94ap") ||
            !strcmp(dev().id, "n88ap"));
}
// Runtime display override (host native resolution on iPhone 17, etc.), applied in select().
void set_screen_override(uint32_t w, uint32_t h, uint32_t scale, uint32_t dot_pitch);
// 64-bit MIG layouts: iOS 6+ (commpage moved off 0x40000000) or Os::mig64.
inline bool mig64() { return os().comm_base != 0x40000000 || os().mig64; }
uint32_t ncpu();                 // dev().ncpu, or PURPLISH_NCPU (1..8) to override for tests
uint32_t physmem_mb();           // dev().physmem_mb, or PURPLISH_PHYSMEM_MB (128..4096) to override for tests
void list(FILE* f);

}  // namespace profile
