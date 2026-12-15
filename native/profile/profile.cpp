// Profile tables and selection (profile/profile.h, profile/README.md).
#include "profile/profile.h"

#include <sys/mount.h>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "kern/kernel.h"

namespace profile {

// ---- devices ----------------------------------------------------------------------------------
static const Device kDevices[] = {
    // iPhone 4 (GSM), 16 GB black. 640x960 retina, 512 MB, A4.
    {"n90ap", "N90AP", "iPhone3,1", "N90AP", "N90DEV", "MC603", "B", "s5l8930x", "RELEASE_ARM_S5L8930X",
     640, 960, 512, 524288, "AppleD1815PMUPowerSource", 1420, nullptr,
     "armv7", 9, 0x0f8fbc06, 0, "AppleCS42L61Audio", "AppleVXD375", nullptr, 1, "Codec", false,
     "inpt=imic"},   // DT audio-codec mic3-intmic (built-in mic)
    // iPhone 5 (GSM), 16 GB black. 640x1136 retina, 1 GB, A6 (Swift, armv7s, 2 cores). Class names from the
    // 10B329 n41 kernelcache. Video decoder: AppleVXD390 (media/vxd.cpp).
    {"n41ap", "N41AP", "iPhone5,1", "N41AP", "N41DEV", "MD297", "B", "s5l8950x", "RELEASE_ARM_S5L8950X",
     640, 1136, 1024, 1048576, "AppleD1972PMUPowerSource", 1440, nullptr,
     "armv7s", 11, 0x1e2d6381, 1300000000, "AppleCS42L65Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L65Audio:Voice:glob=ap2v/ap2d "
     "AppleCS42L65Audio:Reference:glob=ap2x", 2, "Codec", true,
     // DT spi3/audio-codec: mic3a-intmic 'imic' (bottom), mic4a-intmic 'smic', mic4b-intmic 'fmic'.
     // Multi-select: Siri (AVVoiceController) selects the smic + fmic pair at once ("!siz" from the HAL on a single-selector).
     "inpt*=imic/smic/fmic", false, true},
    // iPhone 4S (GSM/CDMA), 16 GB black (iOS 5.0, 5.1.1 and 6.1.3 bring-up). 640x960 retina, 512 MB, A5 (S5L8940X,
    // dual Cortex-A9, armv7, 800 MHz, 1 MB L2 PL310). From the 9A334 n94ap DeviceTree (pmu,d1881, audio-control,cs42l63,
    // vxd,s5l8940x) and kernelcache (AppleD1881PMUPowerSource, AppleCS42L63Audio, AppleVXD390). hw.cpufamily
    // CPUFAMILY_ARM_14 0x96077ef1: the 9A334 kernelcache cpuid code (file offset 0x7e65a) maps MIDR part 0xC09
    // (Cortex-A9) to it. abm_baseband: AppleBaseband entry for locationd's QMI control (main.cpp).
    {"n94ap", "N94AP", "iPhone4,1", "N94AP", "N94DEV", "MD239", "B", "s5l8940x", "RELEASE_ARM_S5L8940X",
     640, 960, 512, 1048576, "AppleD1881PMUPowerSource", 1432, nullptr,
     "armv7", 9, 0x96077ef1, 800000000, "AppleCS42L63Audio", "AppleVXD390",
     "AppleSecondaryAudio:Voice:glob=ap2v/ap2d", 2, "Codec", true,
     "inpt=imic"},   // DT audio-codec mic3-intmic (built-in mic)
    // iPhone 3GS (iOS 3.1.3 bring-up, branch ios-versions), 16 GB black. 320x480, 256 MB, S5L8920 (Cortex-A8), PMU D1755.
    {"n88ap", "N88AP", "iPhone2,1", "N88AP", "N88DEV", "MC131", "B", "s5l8920x", "RELEASE_ARM_S5L8920X",
     320, 480, 256, 262144, "AppleD1755PMUPowerSource", 1219, "AppleM2CLCD",
     "armv7", 9, 0x0f8fbc06, 0, "AppleCS42L61Audio", "AppleVXD375", nullptr, 1, "Codec", false,
     "inpt=imic"},   // built-in mic (iOS 4+; iPhone OS 3 has its own 'inpt' list, audio.cpp)
    // iPhone 2G (iOS 1.0 bring-up, branch ios-versions), 8 GB. 320x480, 128 MB, S5L8900 (ARM1176JZF-S, ARMv6, 412 MHz),
    // 1A543a DeviceTree: compatible M68AP, pmu,pcf50635, audio-control,wm8758 (Wolfson codec), clcd,s5l8900x, mbx,s5l8900x.
    // The IOKit class names below follow those nodes but are not yet checked against the kernelcache (8900 + compressed).
    {"m68ap", "M68AP", "iPhone1,1", "M68AP", "M68DEV", "MA712", "B", "s5l8900x", "RELEASE_ARM_S5L8900X",
     320, 480, 128, 262144, "ApplePCF50635PMUPowerSource", 1400, "AppleH1CLCD",   // 1.0 SpringBoard matches AppleH1CLCD
     // MeCCA (getMeCCAAudioHWDeviceExistsOnSystem) name-matches AppleBasebandOutput / AppleBasebandInput: without
     // both it reads the non-baseband (iPod) routing tables, which lack the ringtone categories, and the
     // speaker/receiver routes go through "Baseband Output" / "Baseband Input" CoreAudio devices.
     "armv6", 6, 0x8ff620d8, 412000000, "AppleWM8758Audio", nullptr,
     "AppleBasebandOutput:Baseband Output;AppleBasebandInput:Baseband Input", 1, "WM8758 Output Device audio0"},
    // iPhone 3G (iPhone OS 2.0 bring-up, branch ios-versions), 8 GB black. Same S5L8900 SoC as the 2G (ARM1176JZF-S,
    // ARMv6, 412 MHz), 128 MB, 320x480; adds 3G baseband and GPS. 5A347 DeviceTree: compatible N82AP, pmu,pcf50635,
    // audio-control,wm8991 (AppleWM8991Audio in the kernelcache), clcd,s5l8900x (AppleH1CLCD), baseband,n82.
    {"n82ap", "N82AP", "iPhone1,2", "N82AP", "N82DEV", "MB046", "B", "s5l8900x", "RELEASE_ARM_S5L8900X",
     320, 480, 128, 262144, "ApplePCF50635PMUPowerSource", 1150, "AppleH1CLCD",
     "armv6", 6, 0x8ff620d8, 412000000, "AppleWM8991Audio", nullptr,
     // UID from Celestial.framework/N82/RouteNameToAudioDeviceUID.plist ("Default"; WM1817 = Apple's WM8991 part).
     "AppleBasebandOutput:Baseband;AppleBasebandInput:Baseband Input", 1, "Codec"},
    // iPhone 5s (GSM) running Greenish full-screen (defaults to iPhone 17: 1206x2622 @3x, 460 ppi; overridden at runtime
    // by the host device's native screen or GREENISH_SCREEN_W/H/SCALE). 1 GB, S5L8960X (Cyclone, arm64, 2 cores, 1.3 GHz).
    {"n51ap", "N51AP", "iPhone6,1", "N51AP", "N51DEV", "ME305", "B", "s5l8960x", "RELEASE_ARM64_S5L8960X",
     1206, 2622, 1024, 1048576, "AppleD1972PMUPowerSource", 1560, nullptr,
     "arm64", 0, 0x37a09642, 1300000000, "AppleCS42L65Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L65Audio:Voice:glob=ap2v/ap2d "
     "AppleCS42L65Audio:Reference:glob=ap2x", 2, "Codec", true, "inpt*=imic/smic/fmic", true, true, true, 3, 460},
    // iPad mini (Wi-Fi, iPad2,5), 16 GB black (iOS 6.1.3 bring-up). 768x1024 at scale 1, 512 MB, A5 (S5L8942X: 32 nm
    // dual Cortex-A9, armv7, 1 GHz, 1 MB L2). From the 10B329 p105ap DeviceTree (pmu,d1946, spi2/audio-codec
    // audio-control,cs42l81 with dmic1a-intmic 'imic', two cs35l19 speaker amps, vxd,s5l8940x) and kernelcache
    // (RELEASE_ARM_S5L8942X, AppleD1946PMUPowerSource, AppleCS42L81Audio, AppleCS35L19Amp, AppleVXD390). No baseband.
    {"p105ap", "P105AP", "iPad2,5", "P105AP", "P105DEV", "MD528", "B", "s5l8942x", "RELEASE_ARM_S5L8942X",
     768, 1024, 512, 1048576, "AppleD1946PMUPowerSource", 4490, nullptr,
     // Audio as on the iPhone 5: output through the CS35L19 Speaker amp (VirtualAudio's speaker-protection routing
     // throws "error getting the speaker device" without it, and mediaserverd hangs), Voice with the
     // mca1/audio-codec-voice data source (ap2v), no Reference.
     "armv7", 9, 0x96077ef1, 1000000000, "AppleCS42L81Audio", "AppleVXD390",
     "AppleCS35L19Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L81Audio:Voice:glob=ap2v", 2, "Codec",
     false, "inpt=imic", false, true, false, 1, 163},
    // iPhone X (GSM, iPhone10,6, D221AP), A11 Bionic (t8015, standard non-PAC arm64, 6 cores, 2.39 GHz), 3 GB RAM.
    // 1125x2436 @3x OLED Super Retina, 458 ppi.
    {"d221ap", "D221AP", "iPhone10,6", "D221AP", "D221DEV", "MQAC2", "B", "t8015", "RELEASE_ARM64_T8015",
     1125, 2436, 3072, 8388608, "AppleD2422PMUPowerSource", 2716, nullptr,
     "arm64", 0, 0xe81e7ef6, 2390000000, "AppleCS42L75Audio", nullptr,
     "AppleCS35L26Audio:Speaker:inpt*=spV0/spI0/spP0/spB0/spV1/spI1/spP1/spB1 AppleCS42L75Audio:Voice:glob=ap2v/ap2d",
     2, "Codec", true, "inpt*=imic/smic/fmic", true, true, false, 3, 458},
};

// iOS 6.1.3 status bar % per CurrentCapacity (UIKit _UIDeviceBatteryDisplayLevel). Unplugged it is
// curved (about capacity / 0.95, 95+ shows 100); charging it is ceil(float(c / 100.f) * 100.f), so
// 15, 27, 30, 54, 60 show one more. Measured on the ios6.1.3 guest with the script `battery` command.
static const uint8_t kIos6BatteryUnplugged[101] = {
    1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 16, 17, 18, 19,
    20, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 38, 39, 40, 41,
    42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62,
    63, 64, 65, 66, 67, 68, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83,
    84, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99, 100, 100, 100, 100, 100,
    100,
};
static const uint8_t kIos6BatteryCharging[101] = {
    1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 16, 17, 18, 19,
    20, 21, 22, 23, 24, 25, 26, 28, 28, 29, 31, 31, 32, 33, 34, 35, 36, 37, 38, 39,
    40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 55, 55, 56, 57, 58, 59,
    61, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79,
    80, 81, 82, 83, 84, 85, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99,
    100,
};

// ---- OS builds (first = default) ---------------------------------------------------------------
static const Os kOses[] = {
    // iOS 6.1.3 (xnu-2107): libsystem split (libsystem_kernel), psynch pthreads, kernelrpc Mach traps
    // (they fall back to MIG), launchd with XPC. The only supported profile, and the default.
    {"ios6.1.3", "10B329", "6.1.3", "13.0.0", 199506, "xnu-2107.2.34~4", &kern::ios6_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging},
    // iOS 6.1.4 (10B350), iPhone 5 only (Apple shipped it for iPhone5,1/5,2 alone). Same kernel family and userland
    // as 6.1.3: its table and flags.
    {"ios6.1.4", "10B350", "6.1.4", "13.0.0", 199506, "xnu-2107.2.34~4", &kern::ios6_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging},
    // iOS 6.1.6 (10B500), iPhone 3GS only (Apple's last 3GS update). Same kernel family and userland as 6.1.3: its
    // table and flags.
    {"ios6.1.6", "10B500", "6.1.6", "13.0.0", 199506, "xnu-2107.2.34~4", &kern::ios6_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging},
    // iOS 7.1.2 (xnu-2423), bring-up, incomplete (branch ios-versions). Starts from the iOS 6 table and flags;
    // deltas get added as the boot finds them.
    {"ios7.1.2", "11D257", "7.1.2", "14.0.0", 199506, "xnu-2423.10.71~1", &kern::ios7_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 7.0.1 (xnu-2423.1), iPhone 5s only (no public 7.0 restore image for it: the 5s shipped with 7.0).
    // Same kernel generation as 7.1.2: same table and flags.
    {"ios7.0.1", "11A470a", "7.0.1", "14.0.0", 199506, "xnu-2423.1.74~2", &kern::ios7_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 8.0 (xnu-2783), iPhone 5s only, bring-up. The iOS 7 flags; table ios8_table (xnu-2782 deltas).
    {"ios8.0", "12A365", "8.0", "14.0.0", 199506, "xnu-2783.1.72~8", &kern::ios8_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 13.7 (build 17H35, xnu-6153, Darwin 19.6.0), iPhone X (D221AP, standard non-PAC arm64).
    {"ios13.7", "17H35", "13.7", "19.6.0", 199506, "xnu-6153.142.1~2", &kern::ios13_table,
     0, 0, 0, true, true, 0, false, false, 0xffff4000, true, true, true, kIos6BatteryUnplugged, kIos6BatteryCharging,
     0x2be00000},
    // iOS 4.2.1 (xnu-1504), the first bring-up target; back in bring-up on branch ios-versions (untested).
    {"ios4.2.1", "8C148", "4.2.1", "10.4.0", 199506, "xnu-1504.58.28~3", &kern::ios4_table,
     2, 1, 1, true, true, 108037ull * 8192, false, false, 0x40000000, false, false, true},
    // iOS 4.0 (build 8A293, xnu-1504, Darwin 10.3.1), bring-up (iPhone 4). Same kernel family as 4.2.1: its table and
    // flags; rootfs volume size from the image (root_disk_bytes 0). Kernel strings are a guess until read from the kernelcache.
    {"ios4.0", "8A293", "4.0", "10.3.1", 199506, "xnu-1504.50.73~2", &kern::ios4_table,
     2, 1, 1, true, true, 0, false, false, 0x40000000, false, false, true, nullptr, nullptr, 0x2fe00000,
     false, false, false, false, false, false, false,
     true},   // new_thread_first (mediaserverd: FigRecorderServerStart race)
    // iOS 4.3.5 (build 8L1, xnu-1735.47, Darwin 11.0.0 like iOS 5), bring-up on branch ios-versions (iPhone 4, iPhone 3GS).
    // Starts from the 4.2.1 row; kern::ios43_table is the iOS 4 table with 428..437 renumbered as in xnu-1878 (from the
    // 8L1 kernelcache syscallnames[]). Rootfs volume size comes from the mounted image (root_disk_bytes 0). Halfway to
    // iOS 5 in userland: io_connect_method in the iOS 6 field order (32-bit), the 216-byte swap block with the iOS 4
    // IOSurface info block, the iOS 5 IOHIDEvent layout (hid/event.cpp), and chosen/display-scale (registry.cpp).
    {"ios4.3.5", "8L1", "4.3.5", "11.0.0", 199506, "xnu-1735.47~1", &kern::ios43_table,
     // 0/0/1: 8L1 libSystem picks the MP lock code (ldrex/strex, dmb) by commpage caps; only OSMemoryBarrier's UP stub.
     0, 0, 1, true, true, 0, false, false, 0x40000000, false, false, true, nullptr, nullptr, 0x2fe00000,
     false,   // port_context32
     false,   // iokit_no_var_output
     false,   // mfb_swap_notify_trace
     false,   // mig64 (mach_vm_* and the commpage stay 32-bit: with it launchd's first fork hangs)
     false,   // surface_info_v5
     true,    // iokit_inband_first (else GetDisplaySize reads 0 scalars out: IOSurface creates of width 0)
     true},   // mfb_swap_v6 (216-byte swap block; the IOSurface info block stays the iOS 4 one)
    // iOS 5.0 (build 9A334, xnu-1878.4.43, Darwin 11.0.0), bring-up on branch ios-versions (iPhone 4S; the same build
    // runs on the iPhone 4). The 9A334 kernelcache syscallnames[] number everything like xnu-2107 (psynch, kevent64,
    // fileport/pid_* at 430..436, shared_region_map_and_slide_np 438), so kern::ios5_table is the iOS 6 table minus the
    // 2107-only calls. ARM commpage still at 0x40000000 (A5 kexts read cpufamily at 0x40000080).
    {"ios5.0", "9A334", "5.0", "11.0.0", 199506, "xnu-1878.4.43~2", &kern::ios5_table,
     0, 0, 0, true, true, 0, false, false, 0x40000000, true, false, true, nullptr, nullptr, 0x2fe00000,
     true,    // port_context32 (libxpc: "Could not get context from Mach port" with a 64-bit reply)
     true,    // iokit_no_var_output
     true,    // mfb_swap_notify_trace
     true,    // mig64 (9A334 mach_vm_allocate reply is 44 bytes; io_connect_method output counts read as 0 otherwise)
     true},   // surface_info_v5
    // iOS 5.1.1 (build 9B206, xnu-1878.11.10), bring-up: starts from the 5.0 row (same kernel family and syscall table); commpage moved to 0xffff1000 (dyld reads it).
    {"ios5.1.1", "9B206", "5.1.1", "11.0.0", 199506, "xnu-1878.11.10~1", &kern::ios5_table,
     0, 0, 0, true, true, 0, false, false, 0xffff1000, true, false, true, nullptr, nullptr, 0x2fe00000,
     true,    // port_context32 (libxpc: "Could not get context from Mach port" with a 64-bit reply)
     true,    // iokit_no_var_output
     true,    // mfb_swap_notify_trace
     true,    // mig64 (9A334 mach_vm_allocate reply is 44 bytes; io_connect_method output counts read as 0 otherwise)
     true},   // surface_info_v5
    // iOS 3.1.3 (xnu-1357), bring-up on branch ios-versions (iPhone 3GS). Same syscall numbers as the iOS 4 table for everything it calls so far;
    // threads come from Mach thread_create_running, not bsdthread_create; no libdispatch.
    {"ios3.1.3", "7E18", "3.1.3", "10.0.0d3", 199506, "xnu-1357.5.30~6", &kern::ios3_table,
     2, 1, 1, true, false, 0, true, true, 0x40000000, false, false,
     true},   // audio_v6: mediaserverd's IOAudio2Device ("Codec"); without it a movie with sound never starts its clock
    // iPhone OS 3.0 (build 7A341), bring-up on the 3GS, 3G and 2G; all three boot to Home with --gl on. Starts from
    // the 3.1.3 row (same xnu-1357 family, ios3_table plus the 2.x 295 for split-seg dylibs: ios30_table; libSystem patch sites 2/1/1 on armv6 and armv7). No dyld shared
    // cache yet (it came with 3.1). Differences from 3.1.3: drags need the 2.x translation event (hid/event.cpp), and
    // on the 2G/3G the display is published as AppleM2CLCD so QuartzCore skips its MBX-only window server
    // (kern/iokit/registry.cpp, kern/bsd_file.cpp access). Kernel strings are a guess until read from the kernelcache.
    {"ios3.0", "7A341", "3.0", "10.0.0d3", 199506, "xnu-1357.2.89~4", &kern::ios30_table,
     2, 1, 1, true, false, 0, true, true, 0x40000000, false, false, true},
    // iPhone OS 1.0 (build 1A543a, Darwin 9.0.0d1), bring-up on branch ios-versions (iPhone 2G). Boots to Home
    // (no GL needed), stock apps run. Starts from the iOS 3 flags and the iOS 4 syscall numbering (kern/syscalls_ios4.cpp ios1_table). No dyld shared cache (it came with
    // 3.1); armv6 binaries. The xnu string is a guess until a kernel from the IPSW is read.
    {"ios1.0", "1A543a", "1.0", "9.0.0d1", 199506, "xnu-933.0.0.203~4", &kern::ios1_table,
     0, 0, 0, true, false, 0, true, true, 0x40000000, false, false, true},
    // iPhone OS 2.0 (build 5A347), bring-up on branch ios-versions (iPhone 3G). Starts from the 1.0 row: armv6, no dyld
    // shared cache (it came with 3.0). Kernel string from the 5A347 kernelcache ("Darwin Kernel Version 9.3.1").
    {"ios2.0", "5A347", "2.0", "9.3.1", 199506, "xnu-1228.6.76~45", &kern::ios2_table,
     2, 1, 0, true, false, 0, true, true, 0x40000000, false, false, true},   // 2/1/0: libSystem SWP sites (patch_swp)
    // iPhone OS 2.2.1 (build 5H11), bring-up on branch ios-versions (iPhone 3G). Same kernel family as 2.0 (xnu-1228,
    // ios2_table) and the 2.0 row's flags; kernel strings are a guess until read from the 5H11 kernelcache.
    {"ios2.2.1", "5H11", "2.2.1", "9.4.1", 199506, "xnu-1228.7.37~4", &kern::ios2_table,
     2, 1, 0, true, false, 0, true, true, 0x40000000, false, false, true},
};

static Profile g_cur;
static Device g_dev_active;
static uint32_t g_over_w = 0, g_over_h = 0, g_over_scale = 0, g_over_ppi = 0;

void set_screen_override(uint32_t w, uint32_t h, uint32_t scale, uint32_t dot_pitch) {
    g_over_w = w & ~1u;
    g_over_h = h & ~1u;
    g_over_scale = scale;
    g_over_ppi = dot_pitch;
}

extern "C" void greenish_set_screen(uint32_t w, uint32_t h, uint32_t scale, uint32_t ppi) {
    set_screen_override(w, h, scale, ppi);
}

std::string Profile::name() const {
    return std::string(os ? os->id : "?") + ":" + (dev ? dev->id : "?");
}

const Profile& current() {
    if (!g_cur.os) {   // nothing selected (unit tests): iOS 6.1.3 on the iPhone 4
        g_cur.os = &kOses[0];
        g_cur.dev = &kDevices[0];
        g_cur.root_disk_bytes = g_cur.os->root_disk_bytes;
    }
    return g_cur;
}

static std::string read_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

// <key>K</key> <string>V</string> in an XML plist.
static std::string plist_string(const std::string& xml, const std::string& key) {
    size_t k = xml.find("<key>" + key + "</key>");
    if (k == std::string::npos) return "";
    size_t s = xml.find("<string>", k);
    size_t e = xml.find("</string>", s);
    if (s == std::string::npos || e == std::string::npos) return "";
    return xml.substr(s + 8, e - s - 8);
}

// Root node property of a flat DeviceTree: {nprops, nchildren, {name[32], len, data}...}.
static std::string dt_root_prop(const std::string& buf, const char* want) {
    size_t pos = 0;
    auto u32 = [&]() -> uint32_t { uint32_t v = 0; if (pos + 4 <= buf.size()) memcpy(&v, buf.data() + pos, 4); pos += 4; return v; };
    uint32_t np = u32();
    u32();
    for (uint32_t i = 0; i < np && pos + 36 <= buf.size(); i++) {
        std::string name(buf.data() + pos, strnlen(buf.data() + pos, 32));
        pos += 32;
        uint32_t len = u32() & 0x7fffffff;
        if (pos + len > buf.size()) break;
        if (name == want) return std::string(buf.data() + pos, strnlen(buf.data() + pos, len));
        pos += (len + 3) & ~3u;
    }
    return "";
}

static const Os* find_os(const std::string& s) {
    for (auto& o : kOses)
        if (s == o.id || s == o.build || s == o.version) return &o;
    return nullptr;
}
static const Device* find_dev(const std::string& s) {
    for (auto& d : kDevices)
        if (strcasecmp(s.c_str(), d.id) == 0 || strcasecmp(s.c_str(), d.compatible) == 0 || s == d.hw_machine) return &d;
    return nullptr;
}

bool select(const std::string& spec, const std::string& root, const std::string& devicetree) {
    std::string os_s = spec, dev_s;
    if (size_t c = spec.find(':'); c != std::string::npos) { os_s = spec.substr(0, c); dev_s = spec.substr(c + 1); }
    const Os* o = nullptr;
    const Device* d = nullptr;
    if (!os_s.empty() && !(o = find_os(os_s))) { fprintf(stderr, "ios-user: unknown OS profile \"%s\"\n", os_s.c_str()); list(stderr); return false; }
    if (!dev_s.empty() && !(d = find_dev(dev_s))) { fprintf(stderr, "ios-user: unknown device profile \"%s\"\n", dev_s.c_str()); list(stderr); return false; }
    std::string build, compat;
    if (!o) {
        std::string xml = read_file(root + "/System/Library/CoreServices/SystemVersion.plist");
        build = plist_string(xml, "ProductBuildVersion");
        o = find_os(build);
        if (!o) {
            o = &kOses[0];
            fprintf(stderr, "ios-user: rootfs build \"%s\" (%s) has no OS profile; using %s\n", build.c_str(),
                    plist_string(xml, "ProductVersion").c_str(), o->id);
        }
    }
    if (!d) {
        if (!devicetree.empty()) compat = dt_root_prop(read_file(devicetree), "compatible");
        d = find_dev(compat);
        if (!d) {
            // No DeviceTree (or an unknown board): the device the OS row was first brought up on.
            const Device* d3gs = find_dev("n88ap");   // iOS 3 was brought up on the 3GS
            const Device* d2g = find_dev("m68ap");   // iPhone OS 1.0 was brought up on the iPhone 2G
            const Device* d3g = find_dev("n82ap");   // iPhone OS 2.0 was brought up on the iPhone 3G
            d = (!strcmp(o->build, "7E18") || !strcmp(o->build, "7A341")) && d3gs ? d3gs : !strcmp(o->build, "1A543a") && d2g ? d2g
                : (!strcmp(o->build, "5A347") || !strcmp(o->build, "5H11")) && d3g ? d3g
                : !strcmp(o->build, "10B350") ? find_dev("n41ap")   // iOS 6.1.4 shipped for the iPhone 5 only
                : !strcmp(o->build, "10B500") && d3gs ? d3gs        // iOS 6.1.6: iPhone 3GS only
                : &kDevices[0];
            if (!compat.empty()) fprintf(stderr, "ios-user: DeviceTree \"%s\" has no device profile; using %s\n", compat.c_str(), d->id);
        }
    }
    if (atoi(o->version) < 6)
        fprintf(stderr, "ios-user: WARNING: profile %s is in bring-up and untested; iOS 6.1.3 is the supported target.\n", o->id);
    g_cur.os = o;
    g_dev_active = *d;
    uint32_t ow = g_over_w, oh = g_over_h, os = g_over_scale, op = g_over_ppi;
    if (const char* e = getenv("GREENISH_SCREEN_W"); e && atoi(e) >= 320) ow = (uint32_t)atoi(e) & ~1u;
    if (const char* e = getenv("GREENISH_SCREEN_H"); e && atoi(e) >= 480) oh = (uint32_t)atoi(e) & ~1u;
    if (const char* e = getenv("GREENISH_SCREEN_SCALE"); e && atoi(e) >= 1 && atoi(e) <= 4) os = (uint32_t)atoi(e);
    if (const char* e = getenv("GREENISH_DOT_PITCH"); e && atoi(e) >= 100) op = (uint32_t)atoi(e);
    if (ow && oh) { g_dev_active.screen_w = ow; g_dev_active.screen_h = oh; }
    if (os) g_dev_active.display_scale = os;
    if (op) g_dev_active.dot_pitch = op;
    g_cur.dev = &g_dev_active;
    g_cur.root_disk_bytes = o->root_disk_bytes;
    if (!g_cur.root_disk_bytes) {
        struct statfs sf;
        if (statfs(root.c_str(), &sf) == 0) g_cur.root_disk_bytes = (uint64_t)sf.f_blocks * sf.f_bsize;
        if (!g_cur.root_disk_bytes) g_cur.root_disk_bytes = 512ull << 20;
    }
    fprintf(stderr, "ios-user: profile %s (iOS %s %s, %s %s, %ux%u @%ux %uppi)\n", g_cur.name().c_str(), o->version, o->build,
            g_dev_active.hw_machine, g_dev_active.compatible, g_dev_active.screen_w, g_dev_active.screen_h,
            g_dev_active.display_scale ? g_dev_active.display_scale : (g_dev_active.screen_w >= 640 ? 2u : 1u),
            g_dev_active.dot_pitch);
    return true;
}

uint32_t ncpu() {
    static const uint32_t over = [] {
        const char* v = getenv("PURPLISH_NCPU");
        int n = v ? atoi(v) : 0;
        return n >= 1 && n <= 8 ? (uint32_t)n : 0u;
    }();
    return over ? over : dev().ncpu;
}

uint32_t physmem_mb() {
    static const uint32_t over = [] {
        const char* v = getenv("PURPLISH_PHYSMEM_MB");
        int n = v ? atoi(v) : 0;
        return n >= 128 && n <= 4096 ? (uint32_t)n : 0u;
    }();
    return over ? over : dev().physmem_mb;
}

void list(FILE* f) {
    fprintf(f, "OS profiles:");
    for (auto& o : kOses) fprintf(f, " %s (%s)", o.id, o.build);
    fprintf(f, "\ndevice profiles:");
    for (auto& d : kDevices) fprintf(f, " %s (%s)", d.id, d.hw_machine);
    fprintf(f, "\n");
}

}  // namespace profile
