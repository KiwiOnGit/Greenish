// IPSW -> rootfs directory + DeviceTree. Pure C++17; deps: zlib, libbz2, CommonCrypto (macOS and iOS).
// Stages: zip -> (encrcdsa decrypt) -> UDIF dmg -> HFS+ -> files in a plain directory.
// No hdiutil, no shell: runs inside an iOS app. Nothing here links against the emulator core.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ipsw {

// Random-access byte source. read() returns false on short read or error.
struct BlockDev {
    virtual ~BlockDev() {}
    virtual uint64_t size() const = 0;
    virtual bool read(uint64_t off, void* buf, size_t len) = 0;
};
using DevPtr = std::shared_ptr<BlockDev>;

DevPtr open_file(const std::string& path, std::string* err);

// Remote file over HTTP(S) range requests (Apple platforms: NSURLSession). Reads are served from a
// read-ahead window (default 1 MiB), so sequential access costs one request per window.
// Needs a server that honours Range (Apple's CDN does).
DevPtr open_http(const std::string& url, std::string* err);
// Whole-body GET (no Range needed; follows redirects). Returns the HTTP status, 0 on a network error.
long http_fetch(const std::string& url, std::string* body, const char* user_agent = nullptr);

// ---- zip ----
struct ZipEntry { std::string name; uint16_t method = 0; uint64_t csize = 0, usize = 0, local_off = 0; };
class Zip {
public:
    bool open(const std::string& path, std::string* err);
    bool open(DevPtr dev, std::string* err);   // any BlockDev, e.g. open_http() for a remote IPSW
    const std::vector<ZipEntry>& entries() const { return ents_; }
    const ZipEntry* find(const std::string& name) const;
    // Extract to a file (stored or deflate). cb(done,total) returns false to cancel.
    bool extract(const ZipEntry& e, const std::string& dest, const std::function<bool(uint64_t, uint64_t)>& cb, std::string* err);
    bool read_all(const ZipEntry& e, std::vector<uint8_t>* out, std::string* err);   // small entries
private:
    std::string path_;
    DevPtr dev_;
    std::vector<ZipEntry> ents_;
    bool data_off(const ZipEntry& e, uint64_t* off, std::string* err);
};

// ---- encrcdsa (the encrypted rootfs wrapper, hdiutil "encrcdsa" v2, or v1 "cdsaencr" trailer on iPhone OS 1.x) ----
// key36 = the public "VFDecrypt key": 16-byte AES key then 20-byte HMAC-SHA1 key.
bool is_encrcdsa(BlockDev& src);
DevPtr open_encrcdsa(DevPtr src, const uint8_t key36[36], std::string* err);

// ---- UDIF dmg (koly trailer, blkx chunks: raw/zero/zlib/bzip2) ----
struct DmgPart { uint64_t first_byte = 0, bytes = 0; std::string name; };
DevPtr open_udif(DevPtr src, std::vector<DmgPart>* parts, std::string* err);

// ---- HFS+ ----
struct ExtractStats { uint64_t files = 0, dirs = 0, symlinks = 0, hardlinks = 0, bytes = 0, compressed = 0, compressed_skipped = 0, errors = 0; };
// Extracts the volume at byte offset `base` of dev into outdir. Also writes outdir/../<name>.manifest.tsv
// (path, mode, uid, gid) when manifest_path is non-empty. cb(done_bytes,total_bytes) returns false to cancel.
bool hfs_extract(DevPtr dev, uint64_t base, const std::string& outdir, const std::string& manifest_path,
                 ExtractStats* st, const std::function<bool(uint64_t, uint64_t)>& cb, std::string* err);
bool hfs_probe(BlockDev& dev, uint64_t base);

// ---- IMG3 ----
// Decrypts the DATA payload of an IMG3 with AES-CBC (key 16/24/32 bytes, iv 16). Empty key = payload as stored.
// IMG4 (.im4p, A7+) payload, decrypted with key/iv when given.
bool im4p_payload(const std::vector<uint8_t>& im4p, const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv,
                  std::vector<uint8_t>* out, std::string* err);
bool img3_payload(const std::vector<uint8_t>& img3, const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv,
                  std::vector<uint8_t>* out, std::string* err);
// ---- 8900 / IMG2 (iPhone OS 1.x) ----
// The payload of a (possibly 8900-wrapped, possibly 0x837-encrypted) IMG2 file such as DeviceTree.m68ap.img2.
bool img2_payload(const std::vector<uint8_t>& file, std::vector<uint8_t>* out, std::string* err);

// ---- top level ----
struct Keys {
    std::vector<uint8_t> rootfs;       // 36 bytes (empty if the rootfs is not encrypted, e.g. iOS 3)
    std::vector<uint8_t> dt_key, dt_iv;// DeviceTree IMG3 key/iv (empty if the img3 is not encrypted)
};
struct BuildOptions {
    std::string ipsw, outdir;          // ipsw: local path or http(s) URL (only needed parts are fetched)
             // outdir gets rootfs/, DeviceTree.bin, rootfs.manifest.tsv
    std::string board;                 // e.g. "n90ap"; empty = first DeviceTree in the ipsw
    std::string tmpdir;                // for the extracted dmg (default: outdir/.tmp); needs ~ dmg size free
    Keys keys;
    // stage names: "unzip", "decrypt+extract", "devicetree". done/total in bytes. return false to cancel.
    std::function<bool(const char* stage, uint64_t done, uint64_t total)> progress;
    bool keep_dmg = false;
};
struct BuildResult { bool ok = false; std::string error; ExtractStats stats; std::string os_dmg, devicetree; };
BuildResult build_root(const BuildOptions& o);
// Stage 3 alone: a local (possibly encrcdsa-wrapped) dmg -> outdir/rootfs + outdir/rootfs.manifest.tsv.
bool extract_dmg(const std::string& dmg, const Keys& keys, const std::string& outdir, ExtractStats* stats,
                 const std::function<bool(const char* stage, uint64_t, uint64_t)>& progress, std::string* err);

bool parse_hex(const std::string& s, std::vector<uint8_t>* out);

// ---- package (package.mm, Apple only: Foundation for plists) ----
// The Purplish package: <pkgdir>/rootfs, overlay-base, DeviceTree.bin, .purplish-package (stamp).
// Built in <pkgdir>.building, renamed into place only when complete.
struct Firmware {
    const char *profile, *device, *version, *build, *board, *url, *filename;
    uint64_t size;
    const char *rootfs_key, *dt_key, *dt_iv;   // hex
};
// Package dir tag: the major ("6", "7") for the first firmware of a major on a board, the full version ("7.0.1")
// for a later one, so two firmwares of one major on one board do not share a package.
// iOS 7.0.x: launchd overrides (wirelessproxd off) in overlay `ov`; no-op for other builds. Safe to repeat.
bool launchd_overrides(const std::string& rootfs, const std::string& ov, std::string* err);
std::string package_os_tag(const Firmware* fw);
const Firmware* known_firmware(const std::string& profile);   // "ios6.1.3" (iPhone 4) or "ios6.1.3:n41ap"; nullptr if unknown
std::string package_os_tag(const Firmware* fw);   // "6", "2.2.1": the <tag> of the app's ios<tag>-ipsw package dir
struct PackageOptions {
    std::string ipsw, pkgdir, board;   // ipsw: local path or URL
    Keys keys;
    std::string gles_override;         // guest OpenGLES override binary (empty = none)
    std::string gscap_plist;           // native/tools/ios6/GSCapabilities.plist (empty = none; iOS 6 needs it)
    // build_root stages + "overlay". return false to cancel.
    std::function<bool(const char* stage, uint64_t done, uint64_t total)> progress;
};
struct PackageResult { bool ok = false; std::string error; ExtractStats stats; uint64_t pruned = 0; };
PackageResult build_package(const PackageOptions& o);
bool package_ready(const std::string& pkgdir);

// ---- jailbreak (jailbreak.cpp): a Cydia bootstrap unpacked into the overlay ----
struct Bootstrap { const char *url, *sha256; uint64_t size; };
const Bootstrap& cydia_bootstrap_ios6();   // Legacy-iOS-Kit freeze.tar.gz (Cydia 1.1.30), pinned commit
// Download (src: URL or local file; empty = b.url) to dest, checked against b.sha256. A valid dest is kept as is.
bool fetch_bootstrap(const Bootstrap& b, const std::string& src, const std::string& dest,
                     const std::function<bool(uint64_t, uint64_t)>& progress, std::string* err);
struct JailbreakOptions {
    std::string tarball, rootfs, overlay;   // tarball: a fetched (verified) .tar.gz
    std::function<void(uint64_t, uint64_t)> progress;
};
struct JailbreakResult { bool ok = false; std::string error; uint64_t files = 0, dirs = 0, symlinks = 0, skipped = 0, errors = 0, bytes = 0; };
// iOS must be down (the emulator caches the overlay). Never writes into rootfs.
JailbreakResult install_bootstrap(const JailbreakOptions& o);
bool overlay_jailbroken(const std::string& overlay);   // Cydia.app is in the overlay
// Overlays unpacked before the set-user-ID marks existed: mark the bootstrap's setuid files (login, su, cydo)
// that the host stripped. Once per overlay (<overlay>/.ios-user-suid-bootstrap); iOS must be down.
void repair_setuid_marks(const std::string& tarball, const std::string& overlay);
// Substrate safe mode at the next SpringBoard start: writes the marker its loader (DarwinLoader.cpp MSInitialize) leaves
// when SpringBoard crashes, /var/mobile/Library/Preferences/com.saurik.mobilesubstrate.dat. The loader deletes it and
// loads no tweaks in SpringBoard, so a bad tweak can be removed in Cydia. iOS must be down. False if it cannot be written.
bool queue_substrate_safe_mode(const std::string& overlay);

} // namespace ipsw
