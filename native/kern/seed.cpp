// Host-side state written into the overlay at startup (each item only when absent, so a reused
// overlay keeps what the guest changed): fake disk nodes, the guest time zone.
#include "kern/seed.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <CoreFoundation/CoreFoundation.h>
#ifdef IOS_USER_ROOTCA
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <sqlite3.h>
#endif

#include "hid/gps.h"
#include "kern/vfs.h"
#include "profile/profile.h"

namespace kern {

static void be16(unsigned char* p, unsigned v) { p[0] = v >> 8; p[1] = v; }
static void be32(unsigned char* p, unsigned v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

// An HFSX volume header (signature HX, version 5) as on a cleanly unmounted volume:
// kHFSVolumeUnmountedBit (bit 8) set, not journaled, no inconsistency bit. `fsck_hfs -q` reads
// it from the raw device and reports the volume clean.
static void write_disk(const std::string& path, unsigned long long bytes) {
    struct stat st;
    if (stat(path.c_str(), &st) == 0 && st.st_size == 8192) return;
    unsigned char img[8192] = {};
    unsigned char* h = img + 1024;
    be16(h + 0, 0x4858);                       // 'HX'
    be16(h + 2, 5);
    be32(h + 4, 0x80000100);                   // unmounted cleanly (the 8C148 rootfs has the same)
    memcpy(h + 8, "10.0", 4);                  // lastMountedVersion
    unsigned hfs_now = (unsigned)(time(nullptr) + 2082844800u);   // seconds since 1904
    be32(h + 16, hfs_now); be32(h + 20, hfs_now); be32(h + 28, hfs_now);
    be32(h + 40, 8192);                        // blockSize
    be32(h + 44, (unsigned)(bytes / 8192));    // totalBlocks
    be32(h + 48, (unsigned)(bytes / 8192 / 2));// freeBlocks
    be32(h + 56, 0x10000); be32(h + 60, 0x10000);  // rsrc/data clump sizes
    be32(h + 64, 16);                          // nextCatalogID
    if (FILE* f = fopen(path.c_str(), "wb")) { fwrite(img, 1, sizeof img, f); fclose(f); }
}

static void seed_disks(const std::string& overlay) {
    mkdir((overlay + "/dev").c_str(), 0755);
    write_disk(overlay + "/dev/disk0s1", root_disk_bytes());
    write_disk(overlay + "/dev/disk0s2", kDataDiskBytes);
    write_disk(overlay + "/dev/rdisk0s1", root_disk_bytes());
    write_disk(overlay + "/dev/rdisk0s2", kDataDiskBytes);
}

// The guest time zone follows the host's: iOS 4 keeps it as the symlink
// /var/db/timezone/localtime -> /usr/share/zoneinfo/<name> (the rootfs ships US/Pacific);
// CFTimeZone and libc read the zone name from that link. The overlay link (kern/vfs.cpp lets an
// overlay symlink win over the rootfs one) is written when absent, so a zone the guest picks
// in Settings stays on a reused overlay. If the host zone is not in the 2010 zoneinfo, the
// host's current UTC offset as Etc/GMT-N is used.
static void seed_timezone(const std::string& root, const std::string& overlay) {
    std::string link = overlay + "/private/var/db/timezone/localtime";
    struct stat st;
    if (lstat(link.c_str(), &st) == 0) return;
    std::string name;
    char buf[1024];
    ssize_t n = readlink("/etc/localtime", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = 0;
        std::string t = buf;
        size_t z = t.find("zoneinfo/");
        if (z != std::string::npos) name = t.substr(z + 9);
    }
    if (name.empty() || stat((root + "/usr/share/zoneinfo/" + name).c_str(), &st) != 0) {
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        long h = lt.tm_gmtoff / 3600;
        name = h == 0 ? "Etc/GMT" : std::string("Etc/GMT") + (h > 0 ? "-" : "+") + std::to_string(h > 0 ? h : -h);
        if (stat((root + "/usr/share/zoneinfo/" + name).c_str(), &st) != 0) return;
    }
    if (name == "US/Pacific") return;
    mkdir((overlay + "/private").c_str(), 0755);
    mkdir((overlay + "/private/var").c_str(), 0755);
    mkdir((overlay + "/private/var/db").c_str(), 0755);
    mkdir((overlay + "/private/var/db/timezone").c_str(), 0777);
    std::string target = "/usr/share/zoneinfo/" + name;
    if (symlink(target.c_str(), link.c_str()) == 0) fprintf(stderr, "ios-user: guest time zone %s (from the host)\n", name.c_str());
}

// iPod (MobileMusicPlayer) asks itdbprepserver to post-process the iTunes database on every
// launch. While that runs, ITSyncHelper sees the post-process lock held, treats it as a sync
// phase, shows "Syncing / Canceling Sync…" and the app exit(0)s. The post-process never
// finishes for good here (likely MusicLibrary's FairPlay-backed checks: there is no
// com_apple_driver_FairPlayIOKit, and both processes log "cfdcb statusError = -42001/-42180"),
// so it repeats every launch. Nothing can sync to this device, so the job is disabled with an
// overlay copy of its LaunchDaemon plist (Disabled = true): the lookup fails and the app opens
// its library ("No Content"). Written when absent; IOSUSER_ITDBPREP=1 leaves the job enabled.
static void seed_itdbprep(const std::string& root, const std::string& overlay) {
    if (getenv("IOSUSER_ITDBPREP")) return;
    struct stat rst;   // only for builds that ship the job (iOS 4)
    if (stat((root + "/System/Library/LaunchDaemons/com.apple.itdbprep.server.plist").c_str(), &rst) != 0) return;
    std::string dir = overlay + "/System/Library/LaunchDaemons", path = dir + "/com.apple.itdbprep.server.plist";
    struct stat st;
    if (stat(path.c_str(), &st) == 0) return;
    mkdir((overlay + "/System").c_str(), 0755);
    mkdir((overlay + "/System/Library").c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    static const char kPlist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "\t<key>Disabled</key>\n\t<true/>\n"
        "\t<key>Label</key>\n\t<string>com.apple.itdbprep.server</string>\n"
        "\t<key>MachServices</key>\n\t<dict>\n\t\t<key>com.apple.itdbprep.server</key>\n\t\t<true/>\n\t</dict>\n"
        "\t<key>ProgramArguments</key>\n\t<array>\n\t\t<string>/usr/libexec/itdbprepserver</string>\n\t</array>\n"
        "\t<key>ThrottleInterval</key>\n\t<integer>0</integer>\n"
        "\t<key>UserName</key>\n\t<string>mobile</string>\n"
        "</dict>\n</plist>\n";
    if (FILE* f = fopen(path.c_str(), "w")) { fwrite(kPlist, 1, sizeof kPlist - 1, f); fclose(f); }
}

// iOS 6 SpringBoard takes the device capabilities from SpringBoard.app/<hw.model>.plist
// (N90AP.plist) and writes them to the GSCapabilities shm file on every boot. N90AP says
// telephony = true, so with no baseband the status bar sits at "Searching…". An overlay copy
// with telephony = false makes SBTelephonyManager's cellularRadioCapabilityIsActive NO: the
// carrier slot shows the model name ("iPhone"), like a Wi-Fi-only device, next to the Wi-Fi bars.
// any-telephony stays true, so Phone and Messages stay on the Home screen.
// The same copy drops display-mirroring: N94AP (iPhone 4S) says true, and iOS 5 SpringBoard's
// -[SBTVOutController addClone:stevenoteAllowed:] then hands CAWindowServer's "TVOut" display to
// -[CAWindowServerDisplay addClone:options:] unchecked. No TV-out framebuffer is emulated, so that display is nil
// and SpringBoard faults reading address 4 at launch (fastmem hid it: page 0 shares a host page with the image).
// SBPlatformController's infoForCapability: only tests for nil, so false would not do: the key goes.
// iOS 5 only (iOS 6 moved the window server to backboardd; N41AP says true there and boots). Written when absent or
// when it still has display-mirroring; IOSUSER_TELEPHONY=1 keeps telephony stock.
// iOS 4.0 keeps telephony stock: it has no any-telephony key, so telephony = false hides Phone (SBAppTags telephony), and
// with no baseband its status bar shows the model name anyway. It gets cellular-data = true instead: its UIKit
// (+[UIImage getDefaultDesktopImage:...]) picks DefaultWallpaper-iPhone or -iPod by GSSystemGetCellularDataCapability,
// which SpringBoard otherwise only sets from a live baseband. Without it the iPod image is asked for, which iPhone
// firmware lacks (no @2x), and the default wallpaper is black.
static CFPropertyListRef read_plist(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return nullptr;
    std::string buf;
    char tmp[16384];
    for (size_t n; (n = fread(tmp, 1, sizeof tmp, f)) > 0;) buf.append(tmp, n);
    fclose(f);
    CFDataRef in = CFDataCreate(nullptr, (const UInt8*)buf.data(), (CFIndex)buf.size());
    CFPropertyListFormat fmt = kCFPropertyListBinaryFormat_v1_0;
    CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, in, kCFPropertyListMutableContainers, &fmt, nullptr);
    CFRelease(in);
    return pl;
}
static CFMutableDictionaryRef plist_caps(CFPropertyListRef pl) {
    CFMutableDictionaryRef caps = pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()
        ? (CFMutableDictionaryRef)CFDictionaryGetValue((CFDictionaryRef)pl, CFSTR("capabilities")) : nullptr;
    return caps && CFGetTypeID(caps) == CFDictionaryGetTypeID() ? caps : nullptr;
}
// iOS 4.0 UIKit asks for cellular-data (default wallpaper) about 4 s before SpringBoard rewrites the GSCapabilities shm
// file (u32 LE length + binary plist), so that boot reads what the last boot left in the overlay: on the first boot
// after seed_no_telephony changed N90AP.plist it would still say no cellular data (black wallpaper). Set it there too,
// creating the file if absent (SpringBoard replaces it with the full set).
static void seed_ios40_gscap(const std::string& overlay) {
    if (getenv("IOSUSER_TELEPHONY") || strcmp(profile::os().version, "4.0") != 0) return;
    std::string dir = overlay + "/private/var/shm", path = dir + "/GSCapabilities";
    CFMutableDictionaryRef caps = nullptr;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        std::string buf;
        char tmp[16384];
        for (size_t n; (n = fread(tmp, 1, sizeof tmp, f)) > 0;) buf.append(tmp, n);
        fclose(f);
        uint32_t len = 0;
        if (buf.size() >= 4) memcpy(&len, buf.data(), 4);
        if (len && 4 + (size_t)len <= buf.size()) {
            CFDataRef in = CFDataCreate(nullptr, (const UInt8*)buf.data() + 4, (CFIndex)len);
            CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, in, kCFPropertyListMutableContainers, nullptr, nullptr);
            CFRelease(in);
            if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) caps = (CFMutableDictionaryRef)pl;
            else if (pl) CFRelease(pl);
        }
    }
    if (caps && CFDictionaryGetValue(caps, CFSTR("cellular-data")) == kCFBooleanTrue &&
        CFDictionaryGetValue(caps, CFSTR("telephony")) != kCFBooleanFalse) { CFRelease(caps); return; }
    if (!caps) caps = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(caps, CFSTR("cellular-data"), kCFBooleanTrue);
    CFDictionarySetValue(caps, CFSTR("telephony"), kCFBooleanTrue);
    if (CFDataRef out = CFPropertyListCreateData(nullptr, caps, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
        for (const char* d : {"/private", "/private/var", "/private/var/shm"}) mkdir((overlay + d).c_str(), 0755);
        if (FILE* o = fopen(path.c_str(), "wb")) {
            uint32_t len = (uint32_t)CFDataGetLength(out);
            fwrite(&len, 4, 1, o);
            fwrite(CFDataGetBytePtr(out), 1, len, o);
            fclose(o);
        }
        CFRelease(out);
    }
    CFRelease(caps);
}
static void seed_no_telephony(const std::string& root, const std::string& overlay) {
    const bool telephony = getenv("IOSUSER_TELEPHONY") != nullptr;
    const bool no_mirroring = atoi(profile::os().version) == 5;
    const bool ios40 = strcmp(profile::os().version, "4.0") == 0;
    const bool cellular_data = !telephony && ios40, no_telephony = !telephony && !ios40;
    if (atoi(profile::os().version) < 4 || (telephony && !no_mirroring)) return;
    std::string rel = std::string("/System/Library/CoreServices/SpringBoard.app/") + profile::dev().hw_model + ".plist";
    std::string dir = overlay + "/System/Library/CoreServices/SpringBoard.app", path = overlay + rel;
    if (CFPropertyListRef cur = read_plist(path)) {   // overlay copy: keep it unless it still asks for mirroring
        CFMutableDictionaryRef c = plist_caps(cur);
        bool ok = !c || ((!no_mirroring || !CFDictionaryContainsKey(c, CFSTR("display-mirroring"))) &&
                         (!cellular_data || (CFDictionaryContainsKey(c, CFSTR("cellular-data")) &&
                                             CFDictionaryGetValue(c, CFSTR("telephony")) != kCFBooleanFalse)));
        CFRelease(cur);
        if (ok) return;
    }
    CFPropertyListRef pl = read_plist(root + rel);
    if (!pl) return;
    CFMutableDictionaryRef caps = plist_caps(pl);
    if (caps) {
        if (no_telephony) CFDictionarySetValue(caps, CFSTR("telephony"), kCFBooleanFalse);
        if (no_mirroring) CFDictionaryRemoveValue(caps, CFSTR("display-mirroring"));
        if (cellular_data) CFDictionarySetValue(caps, CFSTR("cellular-data"), kCFBooleanTrue);
        if (CFDataRef out = CFPropertyListCreateData(nullptr, pl, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            for (const char* d : {"/System", "/System/Library", "/System/Library/CoreServices"}) mkdir((overlay + d).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
            CFRelease(out);
        }
    }
    CFRelease(pl);
}

// iPhone OS 2.x has no Wi-Fi-only mode to switch on: SpringBoard's -[SBPlatformController hasCapability:] is only
// "key present", and without the telephony key the Phone and Text icons go (MobilePhone's SBAppTags = telephony).
// With telephony and no baseband, CommCenter reports not registered, so the status bar's carrier slot is an
// SBStatusBarNoServiceView with +displayStringForRegistrationStatus: (Searching… / No Service, SpringBoard.strings
// keys SEARCHING and NO_SERVICE). An overlay copy of each SpringBoard.strings with both set to "iPhone" makes that
// slot read like a Wi-Fi-only device (as iOS 6 does here). An empty string would not do: SpringBoard then drops the
// no-service view and shows the empty-carrier and no-signal ("-----") views instead.
// Written when absent; IOSUSER_TELEPHONY=1 leaves the stock strings.
static void seed_ios2_carrier_label(const std::string& root, const std::string& overlay) {
    if (getenv("IOSUSER_TELEPHONY") || profile::os().version[0] != '2' || profile::os().version[1] != '.') return;
    const std::string app = "/System/Library/CoreServices/SpringBoard.app";
    DIR* d = opendir((root + app).c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        size_t n = strlen(e->d_name);
        if (n < 7 || strcmp(e->d_name + n - 6, ".lproj") != 0) continue;
        std::string rel = app + "/" + e->d_name + "/SpringBoard.strings", path = overlay + rel;
        struct stat st;
        if (stat(path.c_str(), &st) == 0) continue;
        FILE* f = fopen((root + rel).c_str(), "rb");
        if (!f) continue;
        std::string buf;
        char tmp[16384];
        for (size_t k; (k = fread(tmp, 1, sizeof tmp, f)) > 0;) buf.append(tmp, k);
        fclose(f);
        CFDataRef in = CFDataCreate(nullptr, (const UInt8*)buf.data(), (CFIndex)buf.size());
        CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, in, kCFPropertyListMutableContainers, nullptr, nullptr);
        CFRelease(in);
        if (!pl) continue;
        if (CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
            CFMutableDictionaryRef s = (CFMutableDictionaryRef)pl;
            bool hit = false;
            for (CFStringRef k : {CFSTR("NO_SERVICE"), CFSTR("SEARCHING")})
                if (CFDictionaryContainsKey(s, k)) { CFDictionarySetValue(s, k, CFSTR("iPhone")); hit = true; }
            if (hit) if (CFDataRef out = CFPropertyListCreateData(nullptr, pl, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
                for (const char* p : {"/System", "/System/Library", "/System/Library/CoreServices", "/System/Library/CoreServices/SpringBoard.app"})
                    mkdir((overlay + p).c_str(), 0755);
                mkdir((overlay + app + "/" + e->d_name).c_str(), 0755);
                if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
                CFRelease(out);
            }
        }
        CFRelease(pl);
    }
    closedir(d);
}

// iPhone OS 1.x SpringBoard shows "Waiting for AT&T activation" until lockdown has SBLockdownEverRegisteredKey
// (NULL domain, a CFBoolean SpringBoard sets on the first network registration). With no baseband that never
// happens, so the data ark (key "-SBLockdownEverRegisteredKey") gets it, as on a phone that once registered.
// Merged into an existing ark; lockdownd keeps keys it does not own when it rewrites the file.
// A fixed device key pair (lockdownd's PKCS#1 PEM files). Without one, lockdownd's first boot makes its own and,
// with no activation record, answers ActivationState "Unactivated": SpringBoard then clears EverRegistered and shows
// "Activate iPhone". With keys present it answers from the ark's cache ("Activated"). The keys only serve iTunes
// pairing, so every install sharing them costs nothing here.
static const char kIos1DevicePrivateKey[] =
    "-----BEGIN RSA PRIVATE KEY-----\n"
    "MIICWwIBAAKBgQC0+8tpM6lasL4vs96YldkFBCOtKbRvo9B+pMtx4A1cUdxUgp22\n"
    "Xpt9DIJ0LsaZrqXpwj3/RR5L9BsI21HSvSaehRWGBqjLB9q84ArCXGaTBF2/HXH0\n"
    "47JDhzEi7BjmGJBr3sSRsfCsipMPWfHOsxBTeU//rkrg51GliOcf1MWPTQIDAQAB\n"
    "AoGAJ1dMojOurp4Y2Xm5+2UnZaW+s5eLN3FekwjziG9xuA27XUt/SPNLzWT4vpSk\n"
    "ayfBvQySOXkm2s/XSJeUM8EWMaVQkKEizNOOIh5GBo4G26uIZ4N+CBuQcd7t1nCU\n"
    "clHUSZ59ZUs2m+gwq1CNSZeJsh1I2ZPji3oLldX46VnTnYECQQDo/8toCCrZIgYa\n"
    "jeyAC4SFYNpy/Vg8SVjNUOjvONPTE3nD2zztrZWUTeaubLWyLVWbYJO2mgNk2IiT\n"
    "y74s6wvxAkEAxtl+pCwlJ19fibeL3Arztrq1g7hwD01cc4LCFbGe72/fnje4Tyvs\n"
    "nEQpVLbV/yNwLJcjSKSxazNtgbn15QGFHQJAAtDUjHVMz0Lx//AnI4UAHPyGp00Y\n"
    "e+IHCLQpnHp7VNmvZwaHPfgTDq/CUelOaNDTcAVCw7oowFc9j0uvCKvugQJAZeGF\n"
    "m0Pq/VNGNd9OzzzlRZg/6+8RqyVt2tkB6++HiRH+tqfBzP6qSh46Nuc+mWxkytPd\n"
    "BhkrtcsxrifDLsQqmQJAKe/3fom6jw/Lar1RwG/b2lDptB3sZEhPZnT9fSE13R5p\n"
    "dELD2GRuyvDVVcm4Uym+sRzNIl5MlXZLy1/q1oDRZA==\n"
    "-----END RSA PRIVATE KEY-----\n";
static const char kIos1DevicePublicKey[] =
    "-----BEGIN RSA PUBLIC KEY-----\n"
    "MIGJAoGBALT7y2kzqVqwvi+z3piV2QUEI60ptG+j0H6ky3HgDVxR3FSCnbZem30M\n"
    "gnQuxpmupenCPf9FHkv0GwjbUdK9Jp6FFYYGqMsH2rzgCsJcZpMEXb8dcfTjskOH\n"
    "MSLsGOYYkGvexJGx8KyKkw9Z8c6zEFN5T/+uSuDnUaWI5x/UxY9NAgMBAAE=\n"
    "-----END RSA PUBLIC KEY-----\n";

static void seed_ios1_lockdown(const std::string& overlay) {
    // iPhone OS 2.x / iOS 3.x SpringBoard (SBLockdownManager) reads the same key and, with no EverRegistered, shows
    // "Waiting for activation" over Home until the phone registers on a network, which never happens here.
    const char v = profile::os().version[0];
    if ((v != '1' && v != '2' && v != '3') || profile::os().version[1] != '.') return;
    std::string dir = overlay + "/private/var/root/Library/Lockdown", path = dir + "/data_ark.plist";
    for (const char* d : {"/private", "/private/var", "/private/var/root", "/private/var/root/Library", "/private/var/root/Library/Lockdown"}) mkdir((overlay + d).c_str(), 0755);
    if (v == '1' || v == '2') for (auto [name, pem] : {std::pair<const char*, const char*>{"/device_private_key.pem", kIos1DevicePrivateKey}, {"/device_public_key.pem", kIos1DevicePublicKey}}) {
        std::string kp = dir + name;
        struct stat st;
        if (stat(kp.c_str(), &st) == 0) continue;   // a key lockdownd made on an earlier boot stays
        if (FILE* o = fopen(kp.c_str(), "wb")) { fwrite(pem, 1, strlen(pem), o); fclose(o); }
    }
    CFMutableDictionaryRef ark = nullptr;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        std::string buf;
        char tmp[16384];
        for (size_t n; (n = fread(tmp, 1, sizeof tmp, f)) > 0;) buf.append(tmp, n);
        fclose(f);
        CFDataRef in = CFDataCreate(nullptr, (const UInt8*)buf.data(), (CFIndex)buf.size());
        CFPropertyListRef pl = CFPropertyListCreateWithData(nullptr, in, kCFPropertyListMutableContainers, nullptr, nullptr);
        CFRelease(in);
        if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) ark = (CFMutableDictionaryRef)pl;
        else if (pl) CFRelease(pl);
    }
    const CFStringRef kAct = CFSTR("com.apple.mobile.lockdown_cache-ActivationState");
    if (ark && CFDictionaryGetValue(ark, CFSTR("-SBLockdownEverRegisteredKey")) == kCFBooleanTrue) {
        CFTypeRef a = CFDictionaryGetValue(ark, kAct);
        CFTypeRef b = CFDictionaryGetValue(ark, CFSTR("-BrickState"));
        // 2.x lockdownd's first boot writes -BrickState true, and SpringBoard then shows "Connect to iTunes".
        bool brick_ok = v != '2' || (b && CFGetTypeID(b) == CFBooleanGetTypeID() && !CFBooleanGetValue((CFBooleanRef)b));
        if (a && CFEqual(a, CFSTR("Activated")) && brick_ok) { CFRelease(ark); return; }
    }   // false (a first boot's SpringBoard writes it) is put right too
    if (!ark) ark = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(ark, CFSTR("-SBLockdownEverRegisteredKey"), kCFBooleanTrue);
    CFDictionarySetValue(ark, kAct, CFSTR("Activated"));
    if (v == '2') CFDictionarySetValue(ark, CFSTR("-BrickState"), kCFBooleanFalse);
    if (CFDataRef out = CFPropertyListCreateData(nullptr, ark, kCFPropertyListXMLFormat_v1_0, 0, nullptr)) {
        for (const char* d : {"/private", "/private/var", "/private/var/root", "/private/var/root/Library"}) mkdir((overlay + d).c_str(), 0755);
        mkdir(dir.c_str(), 0755);
        if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
        CFRelease(out);
    }
    CFRelease(ark);
}

#ifdef IOS_USER_GUEST_VD
#include "purplishvd.inc"
#include "purplishcam.inc"
#endif

// iPhone OS 1.x-3.x: the guest video decoder plugin (media/guest/purplishvd.c) at the paths VideoToolbox loads
// decoders from, over Apple's hardware-specific ones. Rewritten whenever it differs, so a new build replaces it.
static void seed_video_decoders(const std::string& overlay) {
#ifdef IOS_USER_GUEST_VD
    if (!profile::vt_plugins()) return;
    std::string dir = overlay;
    for (const char* d : {"/System", "/System/Library", "/System/Library/VideoDecoders"}) {
        dir = overlay + d;
        mkdir(dir.c_str(), 0755);
    }
    for (const char* name : {"H264H1.videodecoder", "MP4VH1.videodecoder"}) {
        std::string path = dir + "/" + name;
        bool same = false;
        if (FILE* f = fopen(path.c_str(), "rb")) {
            std::string cur(kPurplishVdSize + 1, '\0');
            same = fread(&cur[0], 1, cur.size(), f) == kPurplishVdSize && !memcmp(cur.data(), kPurplishVd, kPurplishVdSize);
            fclose(f);
        }
        if (same) continue;
        if (FILE* f = fopen(path.c_str(), "wb")) {
            fwrite(kPurplishVd, 1, kPurplishVdSize, f);
            fclose(f);
            chmod(path.c_str(), 0755);
        }
    }
#else
    (void)overlay;
#endif
}

// The iPhone 5's gyro video stabilization (a GPU warp in mediaserverd) fails here, and back-camera video mode then
// restarts the session for ever: an overlay copy of AVCaptureSession.plist says the camera has none.
static void seed_no_stabilization(const std::string& root, const std::string& overlay) {
    std::string board = profile::dev().hw_model;
    if (board.size() > 2) board.resize(board.size() - 2);   // N41AP -> N41
    const std::string rel = "/System/Library/Frameworks/MediaToolbox.framework/" + board + "/AVCaptureSession.plist";
    struct stat st;
    if (!stat((overlay + rel).c_str(), &st)) return;
    CFPropertyListRef pl = read_plist(root + rel);
    if (!pl) return;
    bool changed = false;
    auto dict = [](const void* v) { return v && CFGetTypeID(v) == CFDictionaryGetTypeID() ? (CFMutableDictionaryRef)v : nullptr; };
    auto array = [&](CFDictionaryRef d, CFStringRef key) {
        const void* v = d ? CFDictionaryGetValue(d, key) : nullptr;
        return v && CFGetTypeID(v) == CFArrayGetTypeID() ? (CFArrayRef)v : nullptr;
    };
    CFArrayRef devs = array(dict(pl), CFSTR("AVCaptureDevices"));
    for (CFIndex i = 0; devs && i < CFArrayGetCount(devs); i++) {
        CFMutableDictionaryRef d = dict(CFArrayGetValueAtIndex(devs, i));
        if (!d || !CFDictionaryContainsKey(d, CFSTR("stabilizationSupported"))) continue;
        CFDictionarySetValue(d, CFSTR("stabilizationSupported"), kCFBooleanFalse);
        CFArrayRef formats = array(d, CFSTR("formats"));
        for (CFIndex j = 0; formats && j < CFArrayGetCount(formats); j++)
            if (CFMutableDictionaryRef f = dict(CFArrayGetValueAtIndex(formats, j)))
                CFDictionaryRemoveValue(f, CFSTR("SupportedStabilizationMethod"));
        changed = true;
    }
    if (changed)
        if (CFDataRef out = CFPropertyListCreateData(nullptr, pl, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            for (size_t k = rel.find('/', 1); k != std::string::npos; k = rel.find('/', k + 1))
                mkdir((overlay + rel.substr(0, k)).c_str(), 0755);
            if (FILE* o = fopen((overlay + rel).c_str(), "wb")) {
                fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o);
                fclose(o);
            }
            CFRelease(out);
        }
    CFRelease(pl);
}

// iOS 6 camera: the guest capture plugin (media/guest/purplishcam.c) where Celestial loads the AppleH1CamIn one.
static void seed_camera_plugin(const std::string& root, const std::string& overlay) {
#ifdef IOS_USER_GUEST_VD
    if (!profile::camera_plugin()) return;
    seed_no_stabilization(root, overlay);
    std::string dir = overlay;
    for (const char* d : {"/System", "/System/Library", "/System/Library/MediaCapture"}) {
        dir = overlay + d;
        mkdir(dir.c_str(), 0755);
    }
    auto write_cam = [&](const std::string& path) {
        if (FILE* f = fopen(path.c_str(), "rb")) {
            std::string cur(kPurplishCamSize + 1, '\0');
            bool same = fread(&cur[0], 1, cur.size(), f) == kPurplishCamSize && !memcmp(cur.data(), kPurplishCam, kPurplishCamSize);
            fclose(f);
            if (same) return;
        }
        if (FILE* f = fopen(path.c_str(), "wb")) {
            fwrite(kPurplishCam, 1, kPurplishCamSize, f);
            fclose(f);
            chmod(path.c_str(), 0755);
        }
    };
    write_cam(dir + "/H1ISP.mediacapture");
    if (profile::ios8plus() && !strcmp(profile::dev().id, "n51ap")) {
        write_cam(dir + "/H6ISP.mediacapture");
    }
#else
    (void)root, (void)overlay;
#endif
}

// iOS 6: locationd's NMEA provider reads the host location from gps::kDevice (hid/gps.h). Its preferences are in
// mobile's com.apple.locationd domain (locationd writes LastSystemVersion there): NmeaDeviceName is set every boot,
// LocationServicesEnabled (the Settings > Privacy switch, normally turned on in Setup, which NOSETUP skips) only
// when absent, so a user's "off" stays; CompassIgnoreCalibration every boot. IOSUSER_NO_GPS=1 leaves the domain alone.
static void seed_location(const std::string& overlay) {
    if (getenv("IOSUSER_NO_GPS") || atoi(profile::os().version) < 6) return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.locationd.plist";
    CFPropertyListRef pl = read_plist(path);
    CFMutableDictionaryRef d = pl && CFGetTypeID(pl) == CFDictionaryGetTypeID() ? (CFMutableDictionaryRef)pl : nullptr;
    if (!d) {
        if (pl) CFRelease(pl);
        d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    CFStringRef dev = CFStringCreateWithCString(nullptr, gps::kDevice, kCFStringEncodingUTF8);
    CFTypeRef cur = CFDictionaryGetValue(d, CFSTR("NmeaDeviceName"));
    CFTypeRef ign = CFDictionaryGetValue(d, CFSTR("CompassIgnoreCalibration"));
    bool changed = !cur || !CFEqual(cur, dev) || !CFDictionaryContainsKey(d, CFSTR("LocationServicesEnabled")) ||
                   ign != kCFBooleanTrue;
    if (changed) {
        CFDictionarySetValue(d, CFSTR("NmeaDeviceName"), dev);
        // The compass service (hid/, CMHIDCompass) gets the host's field already calibrated by its CoreMotion, so
        // locationd's own calibrator (which wants a figure-eight first and shows "Compass Interference" until then)
        // is skipped.
        CFDictionarySetValue(d, CFSTR("CompassIgnoreCalibration"), kCFBooleanTrue);
        if (!CFDictionaryContainsKey(d, CFSTR("LocationServicesEnabled")))
            CFDictionarySetValue(d, CFSTR("LocationServicesEnabled"), kCFBooleanTrue);
        if (CFDataRef out = CFPropertyListCreateData(nullptr, d, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
            CFRelease(out);
        }
    }
    CFRelease(dev);
    CFRelease(d);
}

// iOS 6 GeoServices picks each service URL from a built-in pair by MobileGestalt InternalBuild (ReleaseType in
// SystemVersion.plist): internal builds use Apple's test hosts (https://gsp17-3-ssl.apple.com, NXDOMAIN now). The
// iPhone/Mac apps mark the overlay internal for unsigned App Store bags (apprt/shared/ipa_server.cpp), so geod asked
// for japan-s3-resources there and never reached the Maps stand-in (net/maps.h). The com.apple.GEO user default of the
// same key wins over both ([GEOConfiguration defaultForKey:defaultValue:]); it is set to the production URL, which is
// what a non-internal build uses anyway. Written every boot; PURPLISH_MAPS=0 / IOSUSER_MAPS=0 leaves it alone.
static void seed_geo_urls(const std::string& overlay) {
    if (profile::os().version[0] != '6') return;
    for (const char* e : {"PURPLISH_MAPS", "IOSUSER_MAPS"})
        if (const char* v = getenv(e); v && !strcmp(v, "0")) return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.GEO.plist";
    CFPropertyListRef pl = read_plist(path);
    CFMutableDictionaryRef d = pl && CFGetTypeID(pl) == CFDictionaryGetTypeID() ? (CFMutableDictionaryRef)pl : nullptr;
    if (!d) {
        if (pl) CFRelease(pl);
        d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    bool changed = false;
    auto set = [&](CFStringRef k, CFStringRef v) {
        CFTypeRef cur = CFDictionaryGetValue(d, k);
        if (!cur || !CFEqual(cur, v)) { CFDictionarySetValue(d, k, v); changed = true; }
    };
    set(CFSTR("GEOVoltaireResourceManifestURL"), CFSTR("http://gspa21.ls.apple.com/config/prod-resources-%@%@-20"));
    set(CFSTR("GEOVoltaireSearchAttributionManifestURL"), CFSTR("http://gspa21.ls.apple.com/config/search-attribution-1"));
    set(CFSTR("GEOLocalizedCategoriesURL"), CFSTR("http://gspa21.ls.apple.com/config/com.apple.GEO.BusinessLocalizedCategories-1.plist"));
    // Search, completions and geocoding are protobuf POSTs (PBRequester) to https://gsp-ssl.ls.apple.com, which the
    // guest cannot trust any more; the stand-in answers them over plain HTTP (net/maps.h).
    set(CFSTR("GEOVoltaireSearchURL"), CFSTR("http://gspa21.ls.apple.com/search.arpc"));
    set(CFSTR("GEOVoltaireCompletionsURL"), CFSTR("http://gspa21.ls.apple.com/auto_complete.arpc"));
    set(CFSTR("GEOForwardGeocoderURL"), CFSTR("http://gspa21.ls.apple.com/fwdgeo.arpc"));
    set(CFSTR("GEOReverseGeocoderURL"), CFSTR("http://gspa21.ls.apple.com/revgeo.arpc"));
    set(CFSTR("GEONetworkDefaultsURL"), CFSTR("https://configuration.apple.com/configurations/pep/config/geo/networkDefaults-5.plist"));
    if (changed)
        if (CFDataRef out = CFPropertyListCreateData(nullptr, d, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
            CFRelease(out);
        }
    CFRelease(d);
}

// iOS 5 / 6 Siri: point assistantd at the ACE stand-in (net/siri.h). Mobile's com.apple.assistant domain
// (AssistantServices ADPreferences) holds "Server Override" (iOS 6: the ACE base URL instead of
// https://guzzoni.apple.com; assistantd only accepts hosts under apple.com, so the name stays and its DNS answer
// is rewritten) and "Authentication Disabled" (skip the session certificate / validation handshake the real
// server ran). Per account ("Accounts" -> id -> dict) the same flag, and on iOS 5, which has no Server Override,
// the account's "Hostname". Written every boot; PURPLISH_SIRI=0 / IOSUSER_SIRI=0 leaves the domain alone.
static void seed_assistant(const std::string& overlay) {
    const char v = profile::os().version[0];
    if ((v != '5' && v != '6') || profile::os().version[1] != '.') return;
    for (const char* e : {"PURPLISH_SIRI", "IOSUSER_SIRI"})
        if (const char* x = getenv(e); x && !strcmp(x, "0")) return;
    const std::string dir = overlay + "/private/var/mobile/Library/Preferences", path = dir + "/com.apple.assistant.plist";
    CFPropertyListRef pl = read_plist(path);
    CFMutableDictionaryRef d = pl && CFGetTypeID(pl) == CFDictionaryGetTypeID() ? (CFMutableDictionaryRef)pl : nullptr;
    if (!d) {
        if (pl) CFRelease(pl);
        d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    static const CFStringRef kUrl = CFSTR("http://guzzoni.apple.com:4443");
    bool changed = false;
    auto set = [&](CFMutableDictionaryRef m, CFStringRef k, CFTypeRef val) {
        CFTypeRef cur = CFDictionaryGetValue(m, k);
        if (!cur || !CFEqual(cur, val)) { CFDictionarySetValue(m, k, val); changed = true; }
    };
    set(d, CFSTR("Authentication Disabled"), kCFBooleanTrue);
    if (v == '6') set(d, CFSTR("Server Override"), kUrl);
    CFTypeRef accts = CFDictionaryGetValue(d, CFSTR("Accounts"));
    if (v == '5' && (!accts || CFGetTypeID(accts) != CFDictionaryGetTypeID() || !CFDictionaryGetCount((CFDictionaryRef)accts))) {
        // iOS 5 keeps the account in memory (Hostname defaulting to https://guzzoni.apple.com, TLS) until a session
        // succeeds: start it with one that has our Hostname. assistantd creates the assistant (CreateAssistant).
        static const CFStringRef kId = CFSTR("5C1D0000-5A5E-4D1D-9A11-000000000001");
        CFMutableDictionaryRef a = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(a, CFSTR("Hostname"), kUrl);
        CFDictionarySetValue(a, CFSTR("Authentication Disabled"), kCFBooleanTrue);
        CFMutableDictionaryRef m = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(m, kId, a);
        CFDictionarySetValue(d, CFSTR("Accounts"), m);
        CFDictionarySetValue(d, CFSTR("Active Account"), kId);
        CFRelease(a);
        CFRelease(m);
        changed = true;
        accts = nullptr;
    }
    if (accts && CFGetTypeID(accts) == CFDictionaryGetTypeID()) {
        CFIndex n = CFDictionaryGetCount((CFDictionaryRef)accts);
        std::vector<const void*> keys(n), vals(n);
        CFDictionaryGetKeysAndValues((CFDictionaryRef)accts, keys.data(), vals.data());
        for (CFIndex i = 0; i < n; i++)
            if (vals[i] && CFGetTypeID(vals[i]) == CFDictionaryGetTypeID()) {
                CFMutableDictionaryRef a = (CFMutableDictionaryRef)vals[i];   // mutable: read with MutableContainers
                set(a, CFSTR("Authentication Disabled"), kCFBooleanTrue);
                if (v == '5') set(a, CFSTR("Hostname"), kUrl);
            }
    }
    if (changed)
        if (CFDataRef out = CFPropertyListCreateData(nullptr, d, kCFPropertyListBinaryFormat_v1_0, 0, nullptr)) {
            for (const char* p : {"/private", "/private/var", "/private/var/mobile", "/private/var/mobile/Library"}) mkdir((overlay + p).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* o = fopen(path.c_str(), "wb")) { fwrite(CFDataGetBytePtr(out), 1, (size_t)CFDataGetLength(out), o); fclose(o); }
            CFRelease(out);
        }
    CFRelease(d);
}

#ifdef IOS_USER_ROOTCA
#include "truststore.inc"
#endif

// iOS 6: the roots securityd trusts are built into its binary (183 of them, from early 2013): most have expired or
// been distrusted since, and the roots today's servers chain to (ISRG Root X1, DigiCert Global Root G2, ...) are
// missing. securityd also trusts the certificates in its trust settings store, /var/Keychains/TrustStore.sqlite3
// (where configuration profiles put their roots); a row with an empty settings array is an anchor for every policy.
// Apple's current root list (tools/truststore) is merged into that store every boot: rows already there (by sha1)
// are kept, so the user's own roots stay. The built-in roots stay trusted too (they cannot be removed from here).
// PURPLISH_ROOTCA=0 / IOSUSER_ROOTCA=0 skips the merge (rows added before stay).
static void seed_truststore(const std::string& overlay) {
#ifdef IOS_USER_ROOTCA
    if (profile::os().version[0] != '6') return;
    for (const char* e : {"PURPLISH_ROOTCA", "IOSUSER_ROOTCA"})
        if (const char* v = getenv(e); v && !strcmp(v, "0")) return;
    for (const char* d : {"/private", "/private/var"}) mkdir((overlay + d).c_str(), 0755);
    const std::string dir = overlay + "/private/var/Keychains", path = dir + "/TrustStore.sqlite3";
    mkdir(dir.c_str(), 0755);
    struct stat st;
    const bool existed = stat(path.c_str(), &st) == 0;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        fprintf(stderr, "[seed] TrustStore: open failed: %s\n", db ? sqlite3_errmsg(db) : "?");
        sqlite3_close(db);
        return;
    }
    if (!existed) chmod(path.c_str(), 0600);
    // securityd's own schema (SecTrustStoreServer), so it accepts a store it did not create.
    sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS tsettings(sha1 BLOB NOT NULL DEFAULT '',subj BLOB NOT NULL DEFAULT '',"
                     "tset BLOB,data BLOB,PRIMARY KEY(sha1));CREATE INDEX IF NOT EXISTS isubj ON tsettings(subj);",
                 nullptr, nullptr, nullptr);
    static const char kTset[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<array/>\n</plist>\n";
    sqlite3_stmt* ins = nullptr;
    int added = 0;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO tsettings(sha1,subj,tset,data) VALUES(?,?,?,?)", -1, &ins, nullptr) == SQLITE_OK) {
        sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
        for (const RootCa& r : kRootCAs) {
            sqlite3_bind_blob(ins, 1, r.sha1, 20, SQLITE_STATIC);
            sqlite3_bind_blob(ins, 2, r.subj, (int)r.subj_len, SQLITE_STATIC);
            sqlite3_bind_blob(ins, 3, kTset, (int)sizeof(kTset) - 1, SQLITE_STATIC);
            sqlite3_bind_blob(ins, 4, r.der, (int)r.der_len, SQLITE_STATIC);
            if (sqlite3_step(ins) == SQLITE_DONE) added += sqlite3_changes(db);
            sqlite3_reset(ins);
        }
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        sqlite3_finalize(ins);
    }
    if (added) fprintf(stderr, "[seed] TrustStore: %d root certificates added\n", added);
    sqlite3_close(db);
#else
    (void)overlay;
#endif
}

#ifdef IOS_USER_ROOTCA
#include "kern/activation_identity.inc"
// AES-GCM from libcommonCrypto (CommonCryptorSPI.h, not in the public SDK headers; exported on macOS and iOS).
extern "C" CCCryptorStatus CCCryptorGCM(CCOperation op, CCAlgorithm alg, const void* key, size_t keyLength,
                                        const void* iv, size_t ivLen, const void* aData, size_t aDataLen,
                                        const void* dataIn, size_t dataInLength, void* dataOut, void* tag,
                                        size_t* tagLength);

// One keychain row in securityd's iOS 6 format (keychain-2(-debug).db, tversion 5). Blob columns hold the SHA-1
// of the attribute value; the full attribute dictionary is a binary plist in `data`, sealed as ks_encrypt_data
// does: u32 version 2, u32 class (6 = "ak"), u32 wrapped-key length, the wrapped key (our AppleKeyStore's wrap,
// kern/iokit/registry.cpp: 8 bytes 0xA6 + the 32-byte key), then AES-256-GCM (no IV) ciphertext and 16-byte tag.
struct KcCol { const char* name; CFTypeRef v; };
static bool kc_insert(sqlite3* db, const char* table, const std::vector<KcCol>& cols) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (const KcCol& c : cols) {
        CFStringRef k = CFStringCreateWithCString(nullptr, c.name, kCFStringEncodingUTF8);
        CFDictionarySetValue(d, k, c.v);
        CFRelease(k);
    }
    CFDataRef pl = CFPropertyListCreateData(nullptr, d, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    CFRelease(d);
    if (!pl) return false;
    uint8_t key[32];
    arc4random_buf(key, sizeof key);
    const size_t n = (size_t)CFDataGetLength(pl);
    std::vector<uint8_t> blob(12 + 40 + n + 16);
    const uint32_t hdr[3] = {2, 6, 40};
    memcpy(blob.data(), hdr, 12);
    memset(blob.data() + 12, 0xA6, 8);
    memcpy(blob.data() + 20, key, 32);
    size_t tl = 16;
    CCCryptorStatus st = CCCryptorGCM(kCCEncrypt, kCCAlgorithmAES, key, 32, nullptr, 0, nullptr, 0, CFDataGetBytePtr(pl), n,
                                      blob.data() + 52, blob.data() + 52 + n, &tl);
    CFRelease(pl);
    if (st != kCCSuccess || tl != 16) return false;

    std::string names, qs;
    for (const KcCol& c : cols) {
        if (!strcmp(c.name, "v_Data")) continue;
        names += c.name, names += ',', qs += "?,";
    }
    std::string sql = std::string("INSERT INTO ") + table + "(" + names + "data) VALUES(" + qs + "?)";
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return false;
    int i = 1;
    for (const KcCol& c : cols) {
        if (!strcmp(c.name, "v_Data")) continue;
        CFTypeID t = CFGetTypeID(c.v);
        if (t == CFNumberGetTypeID()) {
            long long v = 0;
            CFNumberGetValue((CFNumberRef)c.v, kCFNumberLongLongType, &v);
            sqlite3_bind_int64(s, i++, v);
        } else if (t == CFBooleanGetTypeID()) {
            sqlite3_bind_int(s, i++, CFBooleanGetValue((CFBooleanRef)c.v) ? 1 : 0);
        } else if (t == CFDateGetTypeID()) {
            sqlite3_bind_double(s, i++, CFDateGetAbsoluteTime((CFDateRef)c.v));
        } else if (!strcmp(c.name, "agrp") || !strcmp(c.name, "pdmn")) {   // the two TEXT columns, stored as is
            char buf[256] = "";
            CFStringGetCString((CFStringRef)c.v, buf, sizeof buf, kCFStringEncodingUTF8);
            sqlite3_bind_text(s, i++, buf, -1, SQLITE_TRANSIENT);
        } else {   // blob attribute (CFData or CFString as UTF-8): its SHA-1
            std::string bytes;
            if (t == CFDataGetTypeID()) bytes.assign((const char*)CFDataGetBytePtr((CFDataRef)c.v), (size_t)CFDataGetLength((CFDataRef)c.v));
            else {
                char buf[256] = "";
                CFStringGetCString((CFStringRef)c.v, buf, sizeof buf, kCFStringEncodingUTF8);
                bytes = buf;
            }
            uint8_t h[CC_SHA1_DIGEST_LENGTH];
            CC_SHA1(bytes.data(), (CC_LONG)bytes.size(), h);
            sqlite3_bind_blob(s, i++, h, sizeof h, SQLITE_TRANSIENT);
        }
    }
    sqlite3_bind_blob(s, i, blob.data(), (int)blob.size(), SQLITE_TRANSIENT);
    bool ok = sqlite3_step(s) == SQLITE_DONE;
    sqlite3_finalize(s);
    return ok;
}
#endif

// iOS 6: an activation identity in the keychain. lockdownd only gets one from an Apple-signed activation record
// (handle_activate -> store_identity); hacktivated (dev board N90DEV, see sysctl.cpp) it finds none, so
// _load_activation_keypair makes a bare key pair and DeviceCertificate stays unset. apsd's lockdown_copy_identity
// (DeviceCertificate + ActivationPrivateKey from lockdownd) then returns NULL, apsd has no identity, and SpringBoard
// shows "Connect to iTunes to Use Push Notifications" (SBRemoteNotificationNeedIdentityAlert) when an app registers
// for push. lockdownd reads the identity at start up with SecItemCopyMatching (class identity, access group
// lockdown-identities, label com.apple.lockdown.identity.activation): a cert row and a private key row joined by
// public key hash (cert pkhh = key klbl). Seeded here with a fixed self-signed identity (activation_identity.inc)
// when absent. The keychain is securityd's to create: on a brand-new overlay this runs from the next boot on.
// Push itself still does not work (Apple's courier rejects the certificate); only the alert goes.
// IOSUSER_NO_ACTIVATION_IDENTITY=1 skips it (an identity added before stays).
static void seed_activation_identity(const std::string& overlay) {
#ifdef IOS_USER_ROOTCA
    if (profile::os().version[0] != '6') return;
    if (const char* v = getenv("IOSUSER_NO_ACTIVATION_IDENTITY"); v && !strcmp(v, "1")) return;
    const std::string path = overlay + "/private/var/Keychains/keychain-2-debug.db";
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) { sqlite3_close(db); return; }
    static const char kLabel[] = "com.apple.lockdown.identity.activation", kGroup[] = "lockdown-identities";
    uint8_t lh[CC_SHA1_DIGEST_LENGTH];
    CC_SHA1(kLabel, (CC_LONG)strlen(kLabel), lh);
    // Present (ours or a real one) when a cert with the label exists in the group.
    sqlite3_stmt* q = nullptr;
    bool have = true;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM cert WHERE labl=? AND agrp=?", -1, &q, nullptr) == SQLITE_OK) {
        sqlite3_bind_blob(q, 1, lh, sizeof lh, SQLITE_STATIC);
        sqlite3_bind_text(q, 2, kGroup, -1, SQLITE_STATIC);
        have = sqlite3_step(q) == SQLITE_ROW;
        sqlite3_finalize(q);
    }
    if (have) { sqlite3_close(db); return; }

    const uint8_t* c = kActIdentityCert;
    // Offsets into the certificate (openssl asn1parse): serial content 15..35, issuer Name content 52..82, subject
    // Name content 116..146, subject key id = SHA-1 of the RSAPublicKey (the public key hash) at 323..343.
    auto data = [](const uint8_t* p, size_t n) { return CFDataCreate(nullptr, p, (CFIndex)n); };
    auto num = [](int v) { return CFNumberCreate(nullptr, kCFNumberIntType, &v); };
    CFDataRef cert = data(c, kActIdentityCert_len), keyd = data(kActIdentityKey, kActIdentityKey_len);
    CFDataRef slnr = data(c + 15, 20), issr = data(c + 52, 30), subj = data(c + 116, 30), pkh = data(c + 323, 20);
    CFDataRef empty = data(nullptr, 0);
    CFStringRef labl = CFStringCreateWithCString(nullptr, kLabel, kCFStringEncodingUTF8);
    CFStringRef agrp = CFStringCreateWithCString(nullptr, kGroup, kCFStringEncodingUTF8);
    CFDateRef now = CFDateCreate(nullptr, CFAbsoluteTimeGetCurrent()), zero = CFDateCreate(nullptr, 0);
    std::vector<CFTypeRef> own;
    auto n = [&](int v) { CFNumberRef r = num(v); own.push_back(r); return (CFTypeRef)r; };
    const CFTypeRef T = kCFBooleanTrue, F = kCFBooleanFalse;
    std::vector<KcCol> crow = {
        {"cdat", now}, {"mdat", now}, {"ctyp", n(3)}, {"cenc", n(3)}, {"labl", labl}, {"subj", subj}, {"issr", issr},
        {"slnr", slnr}, {"skid", pkh}, {"pkhh", pkh}, {"agrp", agrp}, {"pdmn", CFSTR("ak")}, {"v_Data", cert}};
    std::vector<KcCol> krow = {
        {"cdat", now}, {"mdat", now}, {"kcls", n(1)}, {"labl", labl}, {"perm", T}, {"priv", T}, {"modi", T},
        {"klbl", pkh}, {"atag", empty}, {"crtr", n(0)}, {"type", n(42)}, {"bsiz", n(1024)}, {"esiz", n(1024)},
        {"sdat", zero}, {"edat", zero}, {"sens", F}, {"asen", F}, {"extr", T}, {"next", F}, {"encr", F}, {"decr", T},
        {"drve", T}, {"sign", T}, {"vrfy", F}, {"snrc", F}, {"vyrc", F}, {"wrap", F}, {"unwp", T},
        {"agrp", agrp}, {"pdmn", CFSTR("ak")}, {"v_Data", keyd}};
    sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr);
    bool ok = kc_insert(db, "cert", crow) && kc_insert(db, "keys", krow);
    sqlite3_exec(db, ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
    fprintf(stderr, "[seed] keychain: activation identity %s\n", ok ? "added" : "NOT added");
    for (CFTypeRef r : own) CFRelease(r);
    for (CFTypeRef r : {(CFTypeRef)cert, (CFTypeRef)keyd, (CFTypeRef)slnr, (CFTypeRef)issr, (CFTypeRef)subj, (CFTypeRef)pkh,
                        (CFTypeRef)empty, (CFTypeRef)labl, (CFTypeRef)agrp, (CFTypeRef)now, (CFTypeRef)zero})
        CFRelease(r);
    sqlite3_close(db);
#else
    (void)overlay;
#endif
}

static void seed_ios13(const std::string& overlay) {
    if (atoi(profile::os().version) < 13) return;
    struct stat st{};
    // Disable hardware-specific daemons that spin or crash without real Face ID / cellular baseband.
    std::string dir = overlay + "/private/var/db/com.apple.xpc.launchd";
    std::string path = dir + "/disabled.plist";
    if (stat(path.c_str(), &st) != 0) {
        mkdir((overlay + "/private").c_str(), 0755);
        mkdir((overlay + "/private/var").c_str(), 0755);
        mkdir((overlay + "/private/var/db").c_str(), 0755);
        mkdir(dir.c_str(), 0755);
        static const char kPlist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "\t<key>com.apple.biometrickitd.pearl</key>\n\t<true/>\n"
            "\t<key>com.apple.CommCenter</key>\n\t<true/>\n"
            "\t<key>com.apple.fairplayd.H2</key>\n\t<true/>\n"
            "</dict>\n</plist>\n";
        if (FILE* f = fopen(path.c_str(), "w")) { fwrite(kPlist, 1, sizeof kPlist - 1, f); fclose(f); }
    }
    // Seed com.apple.migration.plist and com.apple.DataMigration.plist with LastBuildVersion =
    // current OS build so com.apple.datamigrator reports "no migration needed" immediately.
    std::string pdir = overlay + "/private/var/mobile/Library/Preferences";
    mkdir((overlay + "/private/var/mobile").c_str(), 0755);
    mkdir((overlay + "/private/var/mobile/Library").c_str(), 0755);
    mkdir(pdir.c_str(), 0755);
    std::string dm =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "\t<key>LastBuildVersion</key>\n\t<string>" + std::string(profile::os().build) + "</string>\n"
        "\t<key>LastSystemVersion</key>\n\t<string>" + std::string(profile::os().build) + "</string>\n"
        "</dict>\n</plist>\n";
    for (const char* name : {"/com.apple.migration.plist", "/com.apple.DataMigration.plist"}) {
        std::string dmpath = pdir + name;
        if (stat(dmpath.c_str(), &st) != 0)
            if (FILE* f = fopen(dmpath.c_str(), "w")) { fwrite(dm.data(), 1, dm.size(), f); fclose(f); }
    }
    // iOS 13 default WWDC 2019 wallpaper is HEIC, which decodes to transparent pixels without
    // hardware HEVC; point iPhone10,6 at the stock iPhone X JPEG wallpaper so ImageIO decodes it
    // cleanly in software on both Lock Screen and Home Screen.
    std::string wpdir = overlay + "/Library/Wallpaper";
    std::string wppath = wpdir + "/DefaultWallpapers.plist";
    if (stat(wppath.c_str(), &st) != 0) {
        mkdir((overlay + "/Library").c_str(), 0755);
        mkdir(wpdir.c_str(), 0755);
        static const char kWp[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "\t<key>iPhone10,6</key>\n\t<dict>\n\t\t<key>default</key>\n\t\t<dict>\n"
            "\t\t\t<key>default</key>\n\t\t\t<dict>\n\t\t\t\t<key>default</key>\n\t\t\t\t<dict>\n"
            "\t\t\t\t\t<key>path</key>\n"
            "\t\t\t\t\t<string>/Library/Wallpaper/Live/iPhone/1010.Pink-D22-D221.wallpaper/1010.Pink-375w-812h@3x~iphone.jpg</string>\n"
            "\t\t\t\t\t<key>type</key>\n\t\t\t\t\t<string>static</string>\n"
            "\t\t\t\t</dict>\n\t\t\t</dict>\n\t\t</dict>\n\t</dict>\n"
            "</dict>\n</plist>\n";
        if (FILE* f = fopen(wppath.c_str(), "w")) { fwrite(kWp, 1, sizeof kWp - 1, f); fclose(f); }
    }
    // Pre-cache ActivationState = Activated in Lockdown's data_ark.plist so Setup.app lets the
    // user walk straight through Setup Assistant without hitting an Apple activation wall.
    std::string lddir = overlay + "/private/var/root/Library/Lockdown";
    std::string ldpath = lddir + "/data_ark.plist";
    if (stat(ldpath.c_str(), &st) != 0) {
        mkdir((overlay + "/private/var/root").c_str(), 0755);
        mkdir((overlay + "/private/var/root/Library").c_str(), 0755);
        mkdir(lddir.c_str(), 0700);
        static const char kArk[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "\t<key>-DarkProductVersion</key>\n\t<string>13.7</string>\n"
            "\t<key>-DeviceName</key>\n\t<string>iPhone</string>\n"
            "\t<key>-ProtocolVersion</key>\n\t<string>2</string>\n"
            "\t<key>com.apple.mobile.lockdown_cache-ActivationState</key>\n\t<string>Activated</string>\n"
            "</dict>\n</plist>\n";
        if (FILE* f = fopen(ldpath.c_str(), "w")) { fwrite(kArk, 1, sizeof kArk - 1, f); fclose(f); }
    }
}

void seed_overlay(const std::string& root, const std::string& overlay) {
    if (overlay.empty()) return;
    seed_disks(overlay);
    seed_timezone(root, overlay);
    // iPhone OS 1.x: launchctl binds launchd's job sockets itself and never creates parent directories; lockdownd's is
    // /var/run/lockdown/localcomm (the rootfs's /private/var has no run/lockdown). Before binding, its boot cleanup
    // remove()s every entry of /var/run, which keeps a directory that is not empty: on a phone the socket file left
    // by the previous boot keeps lockdown/. Seed that state (an empty stale localcomm, which launchctl unlinks before
    // bind); without it the check-in has no socket, lockdownd exits 1 and SpringBoard waits for it forever.
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') {
        mkdir((overlay + "/private").c_str(), 0755);
        mkdir((overlay + "/private/var").c_str(), 0755);
        mkdir((overlay + "/private/var/run").c_str(), 0775);
        mkdir((overlay + "/private/var/run/lockdown").c_str(), 0755);
        std::string stale = overlay + "/private/var/run/lockdown/localcomm";
        struct stat st;
        if (lstat(stale.c_str(), &st) != 0)
            if (FILE* f = fopen(stale.c_str(), "w")) fclose(f);
        // The media tree a restore leaves under root's home (1.x apps run as root). Without iTunes_Control the
        // iPod app stays blank (no tab bar, no "No Content" page).
        for (const char* d : {"/private/var/root", "/private/var/root/Media", "/private/var/root/Media/iTunes_Control",
                              "/private/var/root/Media/iTunes_Control/iTunes", "/private/var/root/Media/iTunes_Control/Music"})
            mkdir((overlay + d).c_str(), 0755);
    }
    seed_ios1_lockdown(overlay);
    seed_itdbprep(root, overlay);
    seed_no_telephony(root, overlay);
    seed_ios40_gscap(overlay);
    seed_ios2_carrier_label(root, overlay);
    seed_video_decoders(overlay);
    seed_camera_plugin(root, overlay);
    seed_location(overlay);
    seed_geo_urls(overlay);
    seed_assistant(overlay);
    seed_truststore(overlay);
    seed_activation_identity(overlay);
    seed_ios13(overlay);
}

}  // namespace kern
