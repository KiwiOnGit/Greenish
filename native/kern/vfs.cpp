#include "profile/profile.h"
#include "kern/vfs.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace kern {

// The iPhone app sandbox refuses to create files named like iOS's own container metadata (EPERM), anywhere in the
// app's container. iOS 8 containermanagerd writes exactly that name into every container it makes, so on the
// iPhone host the file lives under another host name; the guest always sees the real one.
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(IOS_USER_MCM_ALIAS)
static const std::string kMcmGuest = ".com.apple.mobile_container_manager.metadata.plist";
static const std::string kMcmHost = ".purplish-mcm-metadata.plist";
static std::string swap_leaf(const std::string& s, const std::string& from, const std::string& to) {
    if (s.size() > from.size() && s.compare(s.size() - from.size(), from.size(), from) == 0 && s[s.size() - from.size() - 1] == '/')
        return s.substr(0, s.size() - from.size()) + to;
    return s;
}
std::string vfs_host_name(const std::string& s) { return swap_leaf(s, kMcmGuest, kMcmHost); }
std::string vfs_guest_name(const std::string& s) { return s == kMcmHost ? kMcmGuest : swap_leaf(s, kMcmHost, kMcmGuest); }
#else
std::string vfs_host_name(const std::string& s) { return s; }
std::string vfs_guest_name(const std::string& s) { return s; }
#endif

unsigned long long root_disk_bytes() { return profile::current().root_disk_bytes; }


static std::vector<std::string> split(const std::string& in) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= in.size()) {
        size_t j = in.find('/', i);
        if (j == std::string::npos) j = in.size();
        std::string p = in.substr(i, j - i);
        if (!p.empty() && p != ".") parts.push_back(p);
        i = j + 1;
    }
    return parts;
}

std::string Vfs::normalize(const std::string& g, const std::string& cwd) const {
    std::string in = (!g.empty() && g[0] == '/') ? g : (cwd + "/" + g);
    std::vector<std::string> parts;
    for (auto& p : split(in)) {
        if (p == "..") { if (!parts.empty()) parts.pop_back(); }
        else parts.push_back(p);
    }
    std::string out;
    for (auto& p : parts) out += "/" + p;
    return out.empty() ? "/" : out;
}

static std::string g_bt_uart;   // host path the guest's /dev/cu.bluetooth resolves to (start_bt_uart), or ""
static int g_bt_uart_fd = -1;   // guest end of the UART socketpair; each guest open gets a dup of it
static std::atomic<unsigned> g_bt_uart_gen{0};   // bumped on each guest open

static const char* kBtUartPath = "/dev/.ios-user-bt-uart";   // never exists on the host: sys_open maps it to a dup

bool Vfs::start_bt_uart() {
    if (!g_bt_uart.empty()) return true;
    // A socketpair, not a pty: the iOS app sandbox refuses openpty (BlueTool then found no /dev/cu.bluetooth,
    // failed its reset and launchd respawned it in a loop). The guest's serial ioctls are answered in sys_ioctl.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return false;
    int m = sv[0], s = sv[1];
    // Our guest end stays open, so the thread never reads EOF when BlueTool exits. The thread reads what
    // the guest writes (so its writes never block on a full buffer) and answers like a CSR controller:
    //  - H4 (BlueTool's scripts): HCI commands (01 op op len ...) get Command Complete, CSR BCCMD (vendor
    //    opcode 0xfc00) its GETRESP, stray autobaud bytes one HCI Hardware Error event per burst.
    //  - H5 three-wire UART (BTServer after power-on, SLIP frames c0 ... c0): link SYNC/CONFIG answered,
    //    reliable packets acked, HCI commands answered with HCI events on the reliable channel.
    std::thread([m] {
        std::vector<uint8_t> in;
        uint8_t buf[1024];
        static const bool tr = getenv("IOSUSER_BT_TRACE");
        uint8_t txseq = 0, rxack = 0;   // H5: our next sequence number; next sequence we expect from the host
        bool crc = false;               // H5: the host sends a CRC, so we do too
        unsigned gen = 0;
        auto hexlog = [](const char* tag, const uint8_t* p, size_t n) {
            fprintf(stderr, "[bt] %s", tag); for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", p[i]); fprintf(stderr, "\n");
        };
        auto put = [m](const std::vector<uint8_t>& v) { return write(m, v.data(), v.size()) == (ssize_t)v.size(); };
        // HCI event(s) answering one command (event code, len, params), without the H4 0x04 prefix.
        auto answer = [](uint16_t op, const uint8_t* par, size_t plen) {
            std::vector<std::vector<uint8_t>> evs;
            auto cc = [&](std::vector<uint8_t> ret) {   // Command Complete: 1 command allowed, opcode, return params
                std::vector<uint8_t> e = {0x0e, 0, 0x01, (uint8_t)op, (uint8_t)(op >> 8)};
                e.insert(e.end(), ret.begin(), ret.end());
                e[1] = (uint8_t)(e.size() - 2);
                evs.push_back(e);
            };
            auto cs = [&](uint8_t st) { evs.push_back({0x0f, 4, st, 0x01, (uint8_t)op, (uint8_t)(op >> 8)}); };
            static const uint8_t bdaddr[6] = {0x01, 0x23, 0x45, 0x63, 0x1b, 0x00};   // 00:1b:63:45:23:01
            switch (op) {
            case 0xfc00: {   // CSR BCCMD: descriptor, type, len, seq, varid, status, data -> GETRESP
                std::vector<uint8_t> p(par, par + plen);
                if (p.size() >= 11) { p[1] = 1; p[2] = 0; p[9] = 0; p[10] = 0; }
                std::vector<uint8_t> e = {0xff, (uint8_t)p.size()};
                e.insert(e.end(), p.begin(), p.end());
                evs.push_back(e);
                break;
            }
            case 0x1001: cc({0, 0x03, 0x00, 0x00, 0x03, 0x0a, 0x00, 0x3d, 0x14}); break;   // version: 2.0, CSR
            case 0x1002: { std::vector<uint8_t> r(65, 0xff); r[0] = 0; cc(r); break; }       // supported commands
            case 0x1003: cc({0, 0xff, 0xff, 0x8f, 0xfe, 0x9b, 0xf9, 0x00, 0x80}); break;    // LMP features
            case 0x1004: cc({0, plen ? par[0] : (uint8_t)0, 0, 0, 0, 0, 0, 0, 0, 0, 0}); break;
            case 0x1005: cc({0, 0x53, 0x01, 0x40, 0x08, 0x00, 0x08, 0x00}); break;          // buffer size
            case 0x1009: cc({0, bdaddr[0], bdaddr[1], bdaddr[2], bdaddr[3], bdaddr[4], bdaddr[5]}); break;
            case 0x0c14: { std::vector<uint8_t> r(249, 0); memcpy(&r[1], "iPhone", 6); cc(r); break; }
            case 0x0c23: cc({0, 0x0c, 0x02, 0x5a}); break;                // class of device: phone, smartphone
            case 0x0c17: case 0x0c15: cc({0, 0x00, 0x20}); break;         // page / connection accept timeout
            case 0x0c19: case 0x0c44: case 0x0c38: case 0x0c58: case 0x0c11: cc({0, 0x01}); break;
            case 0x0c1b: case 0x0c1d: cc({0, 0x00, 0x08, 0x12, 0x00}); break;   // scan activity
            case 0x0c25: cc({0, 0x60, 0x00}); break;                      // voice setting
            case 0x0c39: cc({0, 0x01, 0x33, 0x8b, 0x9e}); break;          // current IAC LAP: GIAC
            case 0x0c0d: cc({0, 0x10, 0x00, 0x00, 0x00}); break;          // read stored link key: room for 16, none
            case 0x0c12: cc({0, 0x00, 0x00}); break;                      // delete stored link key: 0 deleted
            case 0x0401: cs(0); evs.push_back({0x01, 1, 0}); break;       // inquiry: nothing found
            case 0x0405: cs(0); evs.push_back({0x03, 11, 0x04, 0, 0, plen >= 6 ? par[0] : (uint8_t)0, plen >= 6 ? par[1] : (uint8_t)0,
                         plen >= 6 ? par[2] : (uint8_t)0, plen >= 6 ? par[3] : (uint8_t)0, plen >= 6 ? par[4] : (uint8_t)0,
                         plen >= 6 ? par[5] : (uint8_t)0, 0x01, 0x00}); break;   // create connection: page timeout
            case 0x0419: { cs(0); std::vector<uint8_t> e(2 + 255, 0); e[0] = 0x07; e[1] = 255; e[2] = 0x04;
                           if (plen >= 6) memcpy(&e[3], par, 6); evs.push_back(e); break; }   // remote name: page timeout
            case 0x0406: case 0x0409: case 0x040f: case 0x0411: case 0x0413: case 0x041b: case 0x041c:
            case 0x041d: case 0x0428: case 0x0429: cs(0); break;
            default: cc({0}); break;
            }
            return evs;
        };
        auto bitrev16 = [](uint16_t v) { uint16_t r = 0; for (int i = 0; i < 16; i++) r |= ((v >> i) & 1) << (15 - i); return r; };
        auto crc16 = [&](const std::vector<uint8_t>& d) {   // CRC-CCITT, LSB first, sent bit-reversed (H5/BCSP)
            uint16_t c = 0xffff;
            for (uint8_t b : d) { c ^= b; for (int i = 0; i < 8; i++) c = (c & 1) ? (c >> 1) ^ 0x8408 : c >> 1; }
            return bitrev16(c);
        };
        auto h5send = [&](uint8_t type, bool rel, const std::vector<uint8_t>& pl) {
            std::vector<uint8_t> pk(4);
            pk[0] = (uint8_t)((rel ? txseq : 0) | (rxack << 3) | (crc ? 0x40 : 0) | (rel ? 0x80 : 0));
            pk[1] = (uint8_t)(type | (pl.size() & 0xf) << 4);
            pk[2] = (uint8_t)(pl.size() >> 4);
            pk[3] = (uint8_t)~(pk[0] + pk[1] + pk[2]);
            pk.insert(pk.end(), pl.begin(), pl.end());
            if (crc) { uint16_t c = crc16(pk); pk.push_back((uint8_t)(c >> 8)); pk.push_back((uint8_t)c); }
            if (rel) txseq = (txseq + 1) & 7;
            std::vector<uint8_t> out = {0xc0};
            for (uint8_t b : pk) {
                if (b == 0xc0) out.push_back(0xdb), out.push_back(0xdc);
                else if (b == 0xdb) out.push_back(0xdb), out.push_back(0xdd);
                else out.push_back(b);
            }
            out.push_back(0xc0);
            if (tr) hexlog(">", out.data(), out.size());
            return put(out);
        };
        // One SLIP-decoded H5 packet from the host.
        auto h5recv = [&](std::vector<uint8_t> pk) {
            if (pk.size() < 4 || (uint8_t)(pk[0] + pk[1] + pk[2] + pk[3]) != 0xff) return true;   // bad header
            bool rel = pk[0] & 0x80, hascrc = pk[0] & 0x40;
            uint8_t seq = pk[0] & 7, type = pk[1] & 0xf;
            size_t len = (pk[1] >> 4) | (size_t)pk[2] << 4;
            if (pk.size() < 4 + len) return true;
            crc = hascrc;
            std::vector<uint8_t> pl(pk.begin() + 4, pk.begin() + 4 + len);
            if (type == 15) {   // link control
                if (pl.size() >= 2 && pl[0] == 0x01 && pl[1] == 0x7e) {   // SYNC: (re)start the link
                    txseq = 0; rxack = 0;
                    return h5send(15, false, {0x02, 0x7d});
                }
                if (pl.size() >= 2 && pl[0] == 0x03 && pl[1] == 0xfc) {   // CONFIG: echo the host's config
                    std::vector<uint8_t> r = {0x04, 0x7b};
                    if (pl.size() > 2) r.push_back(pl[2]);
                    return h5send(15, false, r);
                }
                return true;
            }
            if (!rel) return true;   // pure ack / unreliable data
            if (seq != rxack) return h5send(0, false, {});   // duplicate or out of order: re-ack, drop
            rxack = (rxack + 1) & 7;
            if (type == 1 && pl.size() >= 3) {
                uint16_t op = (uint16_t)(pl[0] | pl[1] << 8);
                auto evs = answer(op, pl.data() + 3, std::min<size_t>(pl[2], pl.size() - 3));
                for (auto& e : evs) if (!h5send(4, true, e)) return false;
                return true;
            }
            if (tr) fprintf(stderr, "[bt] h5 type %u len %zu dropped\n", type, len);
            return h5send(0, false, {});
        };
        for (;;) {
            ssize_t n = read(m, buf, sizeof buf);
            if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; }
            if (tr) hexlog("<", buf, (size_t)n);
            unsigned g = g_bt_uart_gen.load();
            if (g != gen) { gen = g; in.clear(); }   // a new open: drop a half-read command of the last one
            in.insert(in.end(), buf, buf + n);
            for (;;) {
                if (!in.empty() && in[0] == 0xc0) {   // H5 SLIP frame
                    auto e = std::find(in.begin() + 1, in.end(), (uint8_t)0xc0);
                    if (e == in.end()) break;
                    std::vector<uint8_t> pk;
                    for (auto it = in.begin() + 1; it != e; ++it) {
                        if (*it == 0xdb && it + 1 != e) {
                            ++it;
                            pk.push_back(*it == 0xdc ? 0xc0 : *it == 0xdd ? 0xdb : *it == 0xde ? 0x11 : *it == 0xdf ? 0x13 : *it);
                        } else pk.push_back(*it);
                    }
                    in.erase(in.begin(), e);   // keep the closing c0: it may open the next frame
                    if (!pk.empty() && !h5recv(pk)) return;
                    continue;
                }
                // BlueTool's autobaud (1A543a 0x3fb4) writes probe bytes (aa 55 a5 5a ...) one at a time and
                // takes any reply as the chip being at its baud rate; then it drains and sends HCI_Reset.
                // A real CSR chip answers stray bytes with an HCI Hardware Error event: send one per burst.
                bool stray = false;
                while (!in.empty() && in[0] != 0x01 && in[0] != 0xc0) in.erase(in.begin()), stray = true;
                if (stray) {
                    static const uint8_t hwerr[] = {0x04, 0x10, 0x01, 0x00};
                    if (write(m, hwerr, sizeof hwerr) < 0) return;
                    continue;
                }
                if (in.empty() || in[0] != 0x01) break;
                if (in.size() < 4 || in.size() < 4u + in[3]) break;
                uint16_t op = (uint16_t)(in[1] | in[2] << 8);
                auto evs = answer(op, in.data() + 4, in[3]);
                in.erase(in.begin(), in.begin() + 4 + in[3]);
                for (auto& e : evs) {
                    e.insert(e.begin(), 0x04);
                    if (!put(e)) return;
                }
            }
        }
    }).detach();
    g_bt_uart_fd = s;
    g_bt_uart = kBtUartPath;
    return true;
}
bool Vfs::is_bt_uart(const std::string& n) { return !g_bt_uart.empty() && n == "/dev/cu.bluetooth"; }
int Vfs::open_bt_uart(const std::string& host_path) {
    if (g_bt_uart_fd < 0 || host_path != kBtUartPath) return -2;
    // A new open starts clean: replies the last opener never read (BTServer found 22 stale bytes) go.
    uint8_t junk[256];
    while (recv(g_bt_uart_fd, junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    g_bt_uart_gen++;
    return dup(g_bt_uart_fd);
}

// Host device nodes the guest may open; every other /dev path resolves into the rootfs
// (where it does not exist), so e.g. /dev/dtracehelper never reaches the host.
static bool host_dev(const std::string& n) {
    return n == "/dev/null" || n == "/dev/zero" || n == "/dev/urandom" || n == "/dev/random" || n == "/dev/tty" ||
           n == "/dev/console" || Vfs::is_bt_uart(n) || (!g_bt_uart.empty() && n == "/dev/btreset");
}
// /dev/console goes to the host's stderr (the host console device is not ours to open).
static std::string host_dev_path(const std::string& n) {
    if (Vfs::is_bt_uart(n)) return g_bt_uart;
    if (n == "/dev/btreset") return "/dev/null";   // the chip's reset line: BlueTool opens it to hold reset, closes to release
    return n == "/dev/console" ? "/dev/stderr" : n;
}

// True if host path h (in the rootfs) is a symlink; target = its target ("" if readlink failed). Cached when an
// overlay takes all writes (the rootfs is then read-only): canonical() asks this for every path component.
bool Vfs::root_link(const std::string& h, std::string& target) const {
    if (!overlay.empty()) {
        std::shared_lock<std::shared_mutex> g(rlink_mu);
        auto it = rlink.find(h);
        if (it != rlink.end()) {
            if (it->second.size() == 1 && it->second[0] == '\x01') return false;
            target = it->second;
            return true;
        }
    }
    struct stat st;
    bool link = lstat(h.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
    target.clear();
    if (link) {
        char buf[1024];
        ssize_t n = readlink(h.c_str(), buf, sizeof buf - 1);
        if (n > 0) target.assign(buf, (size_t)n);
    }
    if (!overlay.empty()) {
        std::unique_lock<std::shared_mutex> g(rlink_mu);
        if (rlink.size() < 100000) rlink.emplace(h, link ? target : std::string(1, '\x01'));
    }
    return link;
}
static thread_local std::string tl_root;
void Vfs::set_thread_root(const std::string& root) { if (!(tl_root.empty() && root.empty())) tl_root = root; }

std::string Vfs::canonical(const std::string& g, const std::string& cwd, bool follow_last) const {
    const bool rooted = !tl_root.empty();
    auto under_root = [&](const std::string& p) { return p.compare(0, tl_root.size(), tl_root) == 0 && (p.size() == tl_root.size() || p[tl_root.size()] == '/'); };
    std::string in = (!g.empty() && g[0] == '/') ? (rooted && !under_root(g) ? tl_root + g : g) : (cwd + "/" + g);
    if (g.size() > 1 && g.back() == '/') follow_last = true;   // "link/" names the target (POSIX), e.g. lstat("/tmp/")
    if (!overlay.empty()) wh_ensure();
    std::vector<std::string> todo = split(in);
    std::vector<std::string> done;
    const size_t rootdepth = rooted ? split(tl_root).size() : 0;   // ".." stops at the chroot
    int links = 0;
    for (size_t i = 0; i < todo.size(); i++) {
        const std::string& p = todo[i];
        if (p == "..") { if (done.size() > rootdepth) done.pop_back(); continue; }
        done.push_back(p);
        bool last = i + 1 == todo.size();
        if (last && !follow_last) break;
        std::string cur;
        for (auto& d : done) cur += "/" + d;
        if (host_dev(cur)) continue;
        // An overlay symlink wins (the guest replaced a rootfs link, e.g. the time zone link);
        // an overlay file stops the walk; a rootfs symlink (/var, /etc, /tmp) wins over an
        // overlay directory of the same name.
        std::string host;
        struct stat st;
        if (!overlay.empty() && lstat((overlay + cur).c_str(), &st) == 0) {
            if (S_ISLNK(st.st_mode)) host = overlay + cur;
            else if (!S_ISDIR(st.st_mode)) continue;
        }
        std::string target;
        if (host.empty()) {
            if (wh_any.load(std::memory_order_relaxed) && is_whiteout(cur)) continue;   // deleted rootfs link
            if (!root_link(root + cur, target)) continue;
            if (++links > 32) break;
            if (target.empty()) continue;
        } else {
            if (++links > 32) break;
            char buf[1024];
            ssize_t n = readlink(host.c_str(), buf, sizeof buf - 1);
            if (n <= 0) continue;
            target.assign(buf, (size_t)n);
        }
        done.pop_back();
        std::vector<std::string> rest(todo.begin() + i + 1, todo.end());
        std::vector<std::string> t = split(target);
        if (!target.empty() && target[0] == '/') { done.clear(); if (rooted) for (auto& d : split(tl_root)) done.push_back(d); }
        t.insert(t.end(), rest.begin(), rest.end());
        // Restart the walk over the link target plus the remaining components.
        std::vector<std::string> nt;
        for (auto& d : done) nt.push_back(d);
        done.clear();
        nt.insert(nt.end(), t.begin(), t.end());
        todo = nt;
        i = (size_t)-1;
    }
    std::string out;
    for (auto& d : done) out += "/" + d;
    return out.empty() ? "/" : out;
}

int Vfs::disk_dev(const std::string& n) {
    if (n.rfind("/dev/", 0) != 0) return 0;
    if (n == "/dev/disk0s1") return 1;
    if (n == "/dev/disk0s2") return 2;
    if (n == "/dev/rdisk0s1") return 0x11;
    if (n == "/dev/rdisk0s2") return 0x12;
    return 0;
}

unsigned Vfs::guest_dev(const std::string& n) const {
    bool data = n == "/private/var" || n.rfind("/private/var/", 0) == 0 || n == "/var" || n.rfind("/var/", 0) == 0;
    // XNU: st_dev of a file is its mount's device, i.e. the fake disk nodes' rdev (makedev(14, 1) root, (14, 2) data).
    // iPhone OS 1.x libc getfsent builds the root fstab entry with devname(stat("/").st_dev, S_IFBLK), so it needs
    // that match (else fs_spec is NULL: fsck -p and mount -a fail and launchd drops to single user). Only for iOS 1
    // for now; the other profiles keep the host st_dev until they are A/B-checked with it.
    if (profile::os().version[0] == '1' && profile::os().version[1] == '.') return makedev(14, data ? 2 : 1);
    struct stat st;
    if (data) {
        if (!data_dev) data_dev = stat(overlay.empty() ? "/" : overlay.c_str(), &st) == 0 ? (unsigned)st.st_dev : 2;
        return data_dev;
    }
    if (!root_dev) root_dev = stat(root.c_str(), &st) == 0 ? (unsigned)st.st_dev : 1;
    return root_dev;
}

// --- set-user-ID marks -------------------------------------------------------------------------------
static const char* kSuidIndex = "/.ios-user-suid";

void Vfs::note_mode(const std::string& h, int fd, uint32_t mode) const {
    struct stat st;
    if (overlay.empty() || (fd >= 0 ? fstat(fd, &st) : stat(h.c_str(), &st)) != 0 || !S_ISREG(st.st_mode)) return;
    const bool want = mode & S_ISUID;
    if (want && (st.st_mode & S_ISUID)) return;   // the host kept it
    std::lock_guard<std::mutex> g(suid_mu);
    if (!suid_loaded) {
        std::ifstream f(overlay + kSuidIndex);
        uint64_t ino;
        while (f >> ino) suid.insert(ino);
        suid_loaded = true;
    }
    const uint64_t ino = (uint64_t)st.st_ino;
    if (want ? !suid.insert(ino).second : suid.erase(ino) == 0) return;
    std::ofstream f(overlay + kSuidIndex, std::ios::trunc);
    for (uint64_t i : suid) f << i << "\n";
}

bool Vfs::is_setuid(const std::string& h) const {
    struct stat st;
    if (stat(h.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    if (st.st_mode & S_ISUID) return true;
    if (overlay.empty() || h.rfind(overlay, 0) != 0) return false;
    std::lock_guard<std::mutex> g(suid_mu);
    if (!suid_loaded) {
        std::ifstream f(overlay + kSuidIndex);
        uint64_t ino;
        while (f >> ino) suid.insert(ino);
        suid_loaded = true;
    }
    return suid.count((uint64_t)st.st_ino) != 0;
}

// --- whiteouts ---------------------------------------------------------------------------------------
static const char* kWhIndex = "/.ios-user-wh";
static const char* kVoid = "/.ios-user-void";   // never exists: host path of a deleted guest path

void Vfs::wh_load() const {
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh_loaded.load()) return;
    if (!overlay.empty()) {
        std::ifstream f(overlay + kWhIndex);
        std::string line;
        while (std::getline(f, line)) {
            if (line.size() < 4 || line[2] != ' ') continue;
            auto& set = line[1] == 'O' ? opq : wh;
            if (line[0] == '+') set.insert(line.substr(3)); else if (line[0] == '-') set.erase(line.substr(3));
        }
    }
    wh_any = !wh.empty() || !opq.empty();
    wh_loaded.store(true, std::memory_order_release);
}

void Vfs::reset_whiteouts() const {
    std::lock_guard<std::mutex> g(wh_mu);
    wh.clear();
    opq.clear();
    wh_any = false;
    wh_loaded.store(false, std::memory_order_release);
}

void Vfs::wh_log(char op, char kind, const std::string& p) const {
    if (overlay.empty()) return;
    if (FILE* f = fopen((overlay + kWhIndex).c_str(), "a")) {
        fprintf(f, "%c%c %s\n", op, kind, p.c_str());
        fclose(f);
    }
}

bool Vfs::is_whiteout(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(wh_mu);
    for (size_t i = 1; i <= n.size(); i++)
        if ((i == n.size() || n[i] == '/') && wh.count(n.substr(0, i))) return true;
    return false;
}

bool Vfs::is_opaque(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> g(wh_mu);
    return opq.count(n) != 0;
}

bool Vfs::lower_visible(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return true;
    std::lock_guard<std::mutex> g(wh_mu);
    for (size_t i = 1; i < n.size(); i++)
        if (n[i] == '/' && opq.count(n.substr(0, i))) return false;
    return true;
}

bool Vfs::lower_exists(const std::string& n, struct stat* st) const {
    if (is_whiteout(n) || !lower_visible(n)) return false;
    struct stat tmp;
    return lstat((root + n).c_str(), st ? st : &tmp) == 0;
}

void Vfs::add_whiteout(const std::string& n) const {
    if (overlay.empty() || n.size() < 2) return;
    wh_ensure();
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh.insert(n).second) { wh_log('+', 'W', n); wh_any = true; }
}
void Vfs::remove_whiteout(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(wh_mu);
    if (wh.erase(n)) { wh_log('-', 'W', n); wh_any = !wh.empty() || !opq.empty(); }
}
void Vfs::add_opaque(const std::string& n) const {
    if (overlay.empty() || n.size() < 2) return;
    wh_ensure();
    std::lock_guard<std::mutex> g(wh_mu);
    if (opq.insert(n).second) { wh_log('+', 'O', n); wh_any = true; }
}
void Vfs::remove_opaque(const std::string& n) const {
    wh_ensure();
    if (!wh_any.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> g(wh_mu);
    if (opq.erase(n)) { wh_log('-', 'O', n); wh_any = !wh.empty() || !opq.empty(); }
}

// xnu namei(): an empty pathname is ENOENT, never the cwd. "" as the host path gets that from every host call.
// apt 0.7 stat()s "" for a Release.gpg it never had: success there sent If-Modified-Since: now, a 304, and a
// signature check on a file that was never fetched ("Unknown error executing gpgv").
std::string Vfs::resolve(const std::string& g, const std::string& cwd, bool follow_last, std::string* canon) const {
    if (g.empty()) { if (canon) canon->clear(); return ""; }
    std::string n = canonical(g, cwd, follow_last);
    if (canon) *canon = n;
    n = vfs_host_name(n);
    if (host_dev(n)) return host_dev_path(n);
    if (disk_dev(n) && !overlay.empty()) return overlay + n;
    if (!overlay.empty()) {
        wh_ensure();
        bool any = wh_any.load(std::memory_order_relaxed);
        if (any && (n == kWhIndex || is_whiteout(n))) return overlay + kVoid + n;
        std::string o = overlay + n;
        struct stat st;
        if (lstat(o.c_str(), &st) == 0) return o;
        if (any && !lower_visible(n)) return overlay + kVoid + n;
    }
    std::string r = root + n;
    // Greenish: iPhone 5s IPSW only ships -568h@2x and @2x assets. When running at a modern tall resolution
    // (e.g. iPhone 17: 402x874pt @3x -> -874h@3x or @3x), transparently fall back missing height/scale assets
    // (default-874h@3x.png wallpaper, AppIconMask@3x~iphone.png, gradients, UIKit art) to -568h@2x / @2x.
    if (profile::ios8plus() && (n.find("@3x") != std::string::npos || n.find("h@2x") != std::string::npos)) {
        struct stat st;
        if (lstat(r.c_str(), &st) != 0) {
            auto try_alt = [&](const std::string& alt) -> bool {
                std::string ar = root + alt;
                if (lstat(ar.c_str(), &st) == 0) { r = ar; return true; }
                return false;
            };
            // Match -<digits>h@3x or -<digits>h@2x -> -568h@2x or @2x
            size_t at = n.find("@3x");
            bool is3x = (at != std::string::npos);
            if (!is3x) at = n.find("@2x");
            if (at != std::string::npos) {
                size_t dash = at;
                if (at >= 3 && n[at - 1] == 'h') {
                    size_t d = at - 1;
                    while (d > 0 && n[d - 1] >= '0' && n[d - 1] <= '9') d--;
                    if (d > 0 && n[d - 1] == '-') dash = d - 1;
                }
                if (dash < at) {
                    // Has -<digits>h before @3x/@2x: try -568h@2x, then @2x
                    std::string a1 = n.substr(0, dash) + "-568h@2x" + n.substr(at + 3);
                    std::string a2 = n.substr(0, dash) + "@2x" + n.substr(at + 3);
                    if (!try_alt(a1)) try_alt(a2);
                } else if (is3x) {
                    // Plain @3x: try @2x, then -568h@2x
                    std::string a1 = n.substr(0, at) + "@2x" + n.substr(at + 3);
                    std::string a2 = n.substr(0, at) + "-568h@2x" + n.substr(at + 3);
                    if (!try_alt(a1)) try_alt(a2);
                }
            }
        }
    }
    return r;
}

std::string Vfs::resolve_write(const std::string& g, const std::string& cwd, bool follow_last) const {
    if (g.empty()) return "";   // ENOENT, as resolve()
    std::string n = vfs_host_name(canonical(g, cwd, follow_last));
    if (host_dev(n)) return host_dev_path(n);
    if (disk_dev(n) && !overlay.empty()) return overlay + n;
    // Other /dev paths exist nowhere: creating one fails (ENOENT) and never touches the rootfs's /dev
    // (in the apps the rootfs is a plain host dir, so root + n would create files in it).
    if (n.rfind("/dev/", 0) == 0) return overlay.empty() ? root + n : overlay + kVoid + n;
    if (overlay.empty()) return root + n;  // will fail: rootfs is read-only
    std::string o = overlay + n;
    size_t slash = n.rfind('/');
    if (slash == 0 || slash == std::string::npos) {   // directly under /
        if (n == kWhIndex) return overlay + kVoid + n;
    } else {
        std::string parent = n.substr(0, slash);
        struct stat st;
        if (lstat((overlay + parent).c_str(), &st) == 0) {
            if (!S_ISDIR(st.st_mode)) return o;       // overlay file in the way: ENOTDIR from the host
        } else if (is_whiteout(parent)) {
            return o;                                  // deleted parent: ENOENT from the host
        } else {
            // Copy up the parent chain as directories where the rootfs has them.
            for (size_t i = 1; i <= parent.size(); i++) {
                if (i != parent.size() && parent[i] != '/') continue;
                std::string p = parent.substr(0, i);
                struct stat ls;
                if (lstat((overlay + p).c_str(), &st) == 0) {
                    if (!S_ISDIR(st.st_mode)) return o;
                    continue;
                }
                if (!lower_visible(p) || lstat((root + p).c_str(), &ls) != 0) return o;   // missing: ENOENT
                if (!S_ISDIR(ls.st_mode)) return root + n;                                // rootfs file: ENOTDIR
                mkdir((overlay + p).c_str(), (ls.st_mode & 07777) | 0700);
            }
        }
    }
    // Re-creating a deleted rootfs path: lift the whiteout; a new dir must not show the old contents.
    wh_ensure();
    if (wh_any.load(std::memory_order_relaxed)) {
        bool deleted;
        { std::lock_guard<std::mutex> lk(wh_mu); deleted = wh.count(n) != 0; }
        if (deleted) {
            struct stat ls;
            if (lstat((root + n).c_str(), &ls) == 0 && S_ISDIR(ls.st_mode)) add_opaque(n);
            remove_whiteout(n);
        }
    }
    return o;
}

std::string Vfs::to_guest(const std::string& h) const {
    std::string s = vfs_guest_name(h);
    if (!overlay.empty() && s.rfind(overlay, 0) == 0) return s.size() == overlay.size() ? "/" : s.substr(overlay.size());
    if (s.rfind(root, 0) == 0) return s.size() == root.size() ? "/" : s.substr(root.size());
    return s;
}

}  // namespace kern
