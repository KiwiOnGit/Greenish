// Guest networking glue (see net.h). Guest layouts are xnu-1504 armv7 (ILP32), little endian.
#include <filesystem>
#include "net/net.h"
#include "net/weather.h"
#include "net/siri.h"
#include "kern/abi64.h"

#include <fcntl.h>
#include <dlfcn.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <resolv.h>   // after the socket headers; only types and MAXNS are used (libresolv is loaded with dlopen)

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <chrono>
#include <mutex>
#include <set>

#include "kern/iokit/user_client.h"
#include "kern/kernel.h"
#include "net/wifi.h"

namespace net {

Config& config() { static Config c; return c; }

namespace {

// --- interfaces -------------------------------------------------------------------------------
struct Ifc {
    const char* name;
    uint16_t index;
    uint8_t type;        // IFT_*
    uint32_t flags;      // IFF_*
    uint32_t mtu;
    uint8_t mac[6];
    bool has_mac;
    uint32_t addr, mask, brd;   // host order; brd 0 = none
};

const uint8_t kMac[6] = {0x00, 0x26, 0x08, 0x5a, 0x10, 0x01};   // Apple OUI

std::vector<Ifc> interfaces() {
    std::vector<Ifc> v;
    v.push_back({"lo0", 1, 0x18 /* IFT_LOOP */, 0x8049 /* UP|LOOPBACK|RUNNING|MULTICAST */, 16384, {}, false, 0x7f000001, 0xff000000, 0});
    if (enabled()) {
        const Config& c = config();
        Ifc e{"en0", 2, 0x06 /* IFT_ETHER */, 0x8863 /* UP|BROADCAST|RUNNING|SIMPLEX|MULTICAST */, 1500, {}, true,
              c.addr, c.mask, (c.addr & c.mask) | ~c.mask};
        memcpy(e.mac, kMac, 6);
        v.push_back(e);
    }
    return v;
}

bool find_ifc(const char* name, Ifc& out) {
    for (auto& i : interfaces())
        if (strncmp(i.name, name, 16) == 0) { out = i; return true; }
    return false;
}

// --- byte builders ----------------------------------------------------------------------------
struct Buf {
    std::vector<uint8_t> v;
    void u8(uint8_t x) { v.push_back(x); }
    void u16(uint16_t x) { u8(x & 0xff); u8(x >> 8); }
    void u32(uint32_t x) { u16(x & 0xffff); u16(x >> 16); }
    void zero(size_t n) { v.insert(v.end(), n, 0); }
    void pad4() { while (v.size() & 3) u8(0); }
    void set16(size_t at, uint16_t x) { memcpy(v.data() + at, &x, 2); }
    // sockaddr_in, 16 bytes
    void sin(uint32_t a_host) { u8(16); u8(AF_INET); u16(0); uint32_t be = htonl(a_host); u8(be & 0xff); u8((be >> 8) & 0xff); u8((be >> 16) & 0xff); u8(be >> 24); zero(8); }
    // a zero-length sockaddr in a routing message takes sizeof(long) = 4 bytes
    void sa_empty() { zero(4); }
    // sockaddr_dl {len, AF_LINK, index, type, nlen, alen, slen, data[12]}, 20 bytes
    void sdl(const Ifc& i, bool with_mac = true) {
        size_t s = v.size();
        u8(20); u8(18); u16(i.index); u8(i.type);
        u8((uint8_t)strlen(i.name)); u8(with_mac && i.has_mac ? 6 : 0); u8(0);
        uint8_t data[12] = {};
        memcpy(data, i.name, strlen(i.name));
        if (with_mac && i.has_mac) memcpy(data + strlen(i.name), i.mac, 6);
        for (uint8_t b : data) u8(b);
        (void)s;
    }
};

// if_data (32-bit): 8 bytes of u_char, mtu .. xmittiming (16 x u32), timeval (8), 4 x u32 = 96
void if_data(Buf& b, const Ifc& i) {
    b.u8(i.type); b.u8(0); b.u8(0); b.u8(i.has_mac ? 6 : 0); b.u8(i.has_mac ? 14 : 0); b.u8(0); b.u8(0); b.u8(0);
    b.u32(i.mtu);
    b.u32(0);                                              // metric
    b.u32(i.type == 0x06 ? 54000000 : 0);                 // baudrate
    for (int n = 0; n < 13; n++) b.u32(0);                 // packets/bytes/... counters
    b.zero(8);                                             // lastchange
    b.zero(16);
}

// --- routes -----------------------------------------------------------------------------------
constexpr int RTM_VERSION = 5;
constexpr int RTF_UP = 0x1, RTF_GATEWAY = 0x2, RTF_HOST = 0x4, RTF_DONE = 0x40, RTF_CLONING = 0x100, RTF_STATIC = 0x800;
constexpr int RTA_DST = 0x1, RTA_GATEWAY = 0x2, RTA_NETMASK = 0x4, RTA_IFP = 0x10, RTA_IFA = 0x20;
constexpr size_t kRtHdr = 92;   // rt_msghdr: 36 + rt_metrics 56

// rt_msghdr header; returns the start offset (msglen patched by end_msg)
size_t rt_hdr(Buf& b, int type, int index, int flags, int addrs, int pid, int seq, int err) {
    size_t s = b.v.size();
    b.u16(0); b.u8(RTM_VERSION); b.u8((uint8_t)type); b.u16((uint16_t)index); b.u16(0);
    b.u32(flags); b.u32(addrs); b.u32(pid); b.u32(seq); b.u32(err); b.u32(0); b.u32(0);
    b.zero(56);
    return s;
}
void end_msg(Buf& b, size_t s) { b.set16(s, (uint16_t)(b.v.size() - s)); }

struct Route { uint32_t dst, mask, gw; bool gw_link; const Ifc* ifc; int flags; bool host; };

std::vector<Route> routes(const std::vector<Ifc>& ifs) {
    std::vector<Route> r;
    const Ifc* lo = &ifs[0];
    const Ifc* en = ifs.size() > 1 ? &ifs[1] : nullptr;
    if (en) r.push_back({0, 0, config().router, false, en, RTF_UP | RTF_GATEWAY | RTF_STATIC, false});
    r.push_back({0x7f000000, 0xff000000, 0x7f000001, false, lo, RTF_UP | RTF_STATIC, false});
    r.push_back({0x7f000001, 0xffffffff, 0x7f000001, false, lo, RTF_UP | RTF_HOST, true});
    if (en) r.push_back({en->addr & en->mask, en->mask, 0, true, en, RTF_UP | RTF_CLONING | RTF_STATIC, false});
    // Link-local subnet on Wi-Fi (a device's netstat: "169.254 link#N UCS en0"). Apple's Reachability
    // reachabilityForLocalWiFi asks SCNetworkReachability about 169.254.0.0 and calls it Wi-Fi only when the
    // RTM_GET answer has no RTF_GATEWAY (IsDirect); with only the default route, YouTube thought it was on
    // cellular and dropped its Wi-Fi-only streams ("No stream").
    if (en) r.push_back({0xa9fe0000, 0xffff0000, 0, true, en, RTF_UP | RTF_CLONING | RTF_STATIC, false});
    return r;
}

const Route* lookup(const std::vector<Route>& rs, uint32_t d) {
    const Route* best = nullptr;
    for (auto& r : rs)
        if ((d & r.mask) == r.dst && (!best || r.mask > best->mask || (r.mask == best->mask && r.host))) best = &r;
    return best;
}

void put_route(Buf& b, const Route& r, int type, int pid, int seq, bool with_ifp, uint32_t dst_override = 0, bool use_override = false) {
    int addrs = RTA_DST | RTA_GATEWAY | (r.host ? 0 : RTA_NETMASK) | (with_ifp ? RTA_IFP | RTA_IFA : 0);
    size_t s = rt_hdr(b, type, r.ifc->index, r.flags | (type == 4 || type == 0x11 ? RTF_DONE : 0), addrs, pid, seq, 0);
    b.sin(use_override ? dst_override : r.dst);
    if (r.gw_link) b.sdl(*r.ifc, false); else b.sin(r.gw);
    if (!r.host) { if (r.mask == 0) b.sa_empty(); else b.sin(r.mask); }
    if (with_ifp) { b.sdl(*r.ifc); b.sin(r.ifc->addr); }
    end_msg(b, s);
}

// --- emulated sockets -------------------------------------------------------------------------
// The guest holds one end of a host AF_UNIX datagram socketpair; we hold the other (peer). Guest
// writes are intercepted (write_hook) and answered by queueing on the peer, so the guest end is an
// ordinary readable host fd for read/select/poll/kqueue.
enum Kind { kRoute = 1, kSystem = 2, kBpf = 3, kStatus = 4, kCtl = 5 };
struct Emu {
    int kind;
    int peer;
    uint32_t kev[3] = {0, 0, 0};   // PF_SYSTEM: SIOCSKEVFILT {vendor, class, subclass}, 0 = any
    bool connected = false;        // kCtl: connect() to a kernel control done
    uint32_t watching = 0;         // kCtl nstat: providers added with ADD_ALL_SRCS (bit per provider id)
    ~Emu();
};
std::mutex g_kev_mu;
std::vector<std::weak_ptr<Emu>> g_kev_socks;   // live PF_SYSTEM sockets (post_kev) and status devices (post_wifi_status)

std::atomic<int> g_emulated{0};
const char kNstatName[] = "com.apple.network.statistics";
const uint32_t kNstatId = 0x10;   // ctl_id: any non-zero value, ids are handed out at ctl_register
const uint8_t kRouterMac[6] = {0x00, 0x26, 0x08, 0x5a, 0x10, 0xfe};

// /dev/bpf on en0: IPConfiguration's ARP client (MANUAL: conflict probe, router resolution). An ARP
// request for any address on the subnet other than ours is answered as the router; probes for our
// own address get no answer (no conflict). Replies are bpf records: bpf_hdr (32-bit: timeval32,
// caplen, datalen, hdrlen = 18) + the frame, word aligned.
void bpf_write(Emu* e, const uint8_t* p, size_t n) {
    if (n < 42 || p[12] != 0x08 || p[13] != 0x06) return;          // ARP only
    if (p[20] != 0 || p[21] != 1) return;                          // request
    uint32_t spa, tpa;
    memcpy(&spa, p + 28, 4); memcpy(&tpa, p + 38, 4);
    uint32_t t = ntohl(tpa);
    const Config& c = config();
    bool answer = (t & c.mask) == (c.addr & c.mask) && t != c.addr;
    if (c.trace) fprintf(stderr, "[net] bpf ARP who-has %u.%u.%u.%u -> %s\n", t >> 24, (t >> 16) & 255, (t >> 8) & 255, t & 255, answer ? "reply" : "no reply");
    if (!answer) return;
    uint8_t f[42];
    memcpy(f, p + 6, 6); memcpy(f + 6, kRouterMac, 6); f[12] = 0x08; f[13] = 0x06;
    f[14] = 0; f[15] = 1; f[16] = 0x08; f[17] = 0; f[18] = 6; f[19] = 4; f[20] = 0; f[21] = 2;
    memcpy(f + 22, kRouterMac, 6); memcpy(f + 28, &tpa, 4);
    memcpy(f + 32, p + 22, 6); memcpy(f + 38, &spa, 4);
    uint8_t rec[64] = {};
    timeval tv;
    gettimeofday(&tv, nullptr);
    uint32_t h[4] = {(uint32_t)tv.tv_sec, (uint32_t)tv.tv_usec, 42, 42};
    memcpy(rec, h, 16);
    uint16_t hl = 18;
    memcpy(rec + 16, &hl, 2);
    memcpy(rec + 18, f, 42);
    (void)!send(e->peer, rec, 60, MSG_DONTWAIT);
}   // live emulated sockets (write_hook fast path)

// Kernel control "com.apple.network.statistics" (xnu bsd/net/ntstat.c), used by NetworkStatistics'
// NStatManager (locationd, UserEventAgent). Without it NStatManagerCreate fails half way and
// NStatManagerDestroy then dispatch_syncs on a NULL queue (locationd crashed at shutdown). No sources
// are reported: ADD_ALL_SRCS for the route / tcp / udp providers succeeds with nothing to add, a
// query of all sources answers SUCCESS, anything naming a source says ENOENT. Replies are queued on
// the socket before send() returns, as ctl_enqueuedata does from nstat_control_send.
void nstat_send(Emu* e, const uint8_t* p, size_t n) {
    struct Hdr { uint64_t context; uint32_t type, pad; };
    if (n < 8) return;   // xnu checks sizeof(hdr) (a pointer): drop, no reply
    Hdr h{};
    memcpy(&h, p, std::min(n, sizeof h));
    int err = 0;
    auto u32at = [&](size_t off, uint32_t& v) { if (n < off + 4) return false; memcpy(&v, p + off, 4); return true; };
    uint32_t v = 0;
    switch (h.type) {
    case 1002:   // ADD_ALL_SRCS {hdr; u32 provider}
        if (!u32at(16, v)) err = EINVAL;
        else if (v < 1 || v > 3) err = ENOENT;
        else if (e->watching & (1u << v)) err = EALREADY;
        else e->watching |= 1u << v;
        break;
    case 1004:   // QUERY_SRC {hdr; u32 srcref}: NSTAT_SRC_REF_ALL answers SUCCESS
        if (!u32at(16, v)) err = EINVAL;
        else if (v != 0xffffffffu) err = ENOENT;
        break;
    case 1001: err = n < 20 ? EINVAL : ENOENT; break;      // ADD_SRC: no provider entry to look up
    case 1003: case 1005: err = n < 20 ? EINVAL : ENOENT; break;   // REM_SRC, GET_SRC_DESC
    default: err = EINVAL;
    }
    if (config().trace) fprintf(stderr, "[net] nstat request %u -> %d\n", h.type, err);
    uint8_t out[20] = {};
    size_t outn = 16;
    memcpy(out, &h.context, 8);
    if (err) { uint32_t t = 1; memcpy(out + 8, &t, 4); memcpy(out + 16, &err, 4); outn = 20; }   // nstat_msg_error
    else if (h.type != 1002 && h.type != 1004) return;
    (void)!send(e->peer, out, outn, MSG_DONTWAIT);
}

Emu::~Emu() {
    close(peer);
    g_emulated--;
}

// A routing-socket request from the guest -> the reply the kernel would queue on that socket.
std::vector<uint8_t> route_reply(const uint8_t* m, size_t n) {
    Buf b;
    if (n < kRtHdr) return b.v;
    uint8_t type = m[3];
    int32_t addrs, pid, seq;
    memcpy(&addrs, m + 12, 4); memcpy(&pid, m + 16, 4); memcpy(&seq, m + 20, 4);
    if (type == 4 /* RTM_GET */ || type == 0x11 /* RTM_GET_SILENT (no cloning) */) {
        auto ifs = interfaces();
        auto rs = routes(ifs);
        uint8_t fam = n > kRtHdr + 1 && (addrs & RTA_DST) ? m[kRtHdr + 1] : 0;
        const Route* r = nullptr;
        uint32_t d = 0;
        if (fam == AF_INET && n >= kRtHdr + 8) {
            uint32_t be;
            memcpy(&be, m + kRtHdr + 4, 4);
            d = ntohl(be);
            r = lookup(rs, d);
        }
        if (config().trace) fprintf(stderr, "[net] route RTM_GET pid %d seq %d family %u dst 0x%08x -> %s\n", pid, seq, fam, d, r ? r->ifc->name : "ESRCH");
        if (!r) {
            std::vector<uint8_t> out(m, m + n);
            int32_t e = ESRCH;
            memcpy(out.data() + 24, &e, 4);
            out[3] = 4;
            return out;
        }
        put_route(b, *r, 4, pid, seq, true);   // a GET_SILENT reply is an RTM_GET (xnu route_output)
        return b.v;
    }
    // RTM_ADD / DELETE / CHANGE / anything else: echo, done, no error.
    std::vector<uint8_t> out(m, m + n);
    int32_t fl;
    memcpy(&fl, out.data() + 8, 4);
    fl |= RTF_DONE;
    memcpy(out.data() + 8, &fl, 4);
    if (config().trace) {
        fprintf(stderr, "[net] route type %u pid %d seq %d echoed:", type, pid, seq);
        for (size_t i = 0; i < n && i < 160; i += 4) fprintf(stderr, " %08x", *(const uint32_t*)(m + i));
        fprintf(stderr, "\n");
    }
    return out;
}

uint32_t rd32(kern::Kernel& k, uint32_t a) { return k.mem().r32(a); }

void put_sin(uint8_t* p, uint32_t a_host) {
    memset(p, 0, 16);
    p[0] = 16; p[1] = AF_INET;
    uint32_t be = htonl(a_host);
    memcpy(p + 4, &be, 4);
}

std::string ip(uint32_t a) { char b[32]; snprintf(b, sizeof b, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255); return b; }

std::vector<std::string> host_dns() {
    std::vector<std::string> v;
    if (FILE* f = fopen("/etc/resolv.conf", "r")) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char ns[256];
            if (sscanf(line, " nameserver %255s", ns) == 1) {
                in_addr a;
                if (inet_pton(AF_INET, ns, &a) == 1) v.push_back(ns);   // IPv4 only (the guest has no IPv6 address)
            }
        }
        fclose(f);
    }
    // No resolv.conf (an iPhone host): ask the system resolver (libresolv res_ninit reads the live DNS configuration:
    // the Wi-Fi network's, or a VPN's such as Tailscale's 100.100.100.100). A fixed public server can be unreachable
    // there, and a guest lookup then waits for a reply that never comes (Setup's Apple ID step hung on it).
    if (v.empty()) {
        if (void* h = dlopen("/usr/lib/libresolv.9.dylib", RTLD_LAZY)) {
            auto ninit = (int (*)(res_state))dlsym(h, "res_9_ninit");
            auto getsv = (int (*)(res_state, union res_sockaddr_union*, int))dlsym(h, "res_9_getservers");
            auto ndestroy = (void (*)(res_state))dlsym(h, "res_9_ndestroy");
            struct __res_state rs = {};
            if (ninit && getsv && ndestroy && ninit(&rs) == 0) {
                union res_sockaddr_union sv[MAXNS] = {};
                int n = getsv(&rs, sv, MAXNS);
                for (int i = 0; i < n; i++) {
                    char b[INET_ADDRSTRLEN];
                    if (sv[i].sin.sin_family == AF_INET && inet_ntop(AF_INET, &sv[i].sin.sin_addr, b, sizeof b)) v.push_back(b);
                }
                ndestroy(&rs);
            }
        }
    }
    if (v.empty()) v = {"8.8.8.8", "1.1.1.1"};
    return v;
}

// --- IOKit: Wi-Fi controller + en0 ------------------------------------------------------------
std::string b64(const uint8_t* p, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = p[i] << 16 | (i + 1 < n ? p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        o += t[v >> 18]; o += t[(v >> 12) & 63];
        o += i + 1 < n ? t[(v >> 6) & 63] : '=';
        o += i + 2 < n ? t[v & 63] : '=';
    }
    return o;
}

// RequestedFiles on AppleBCMWLANCore: the driver lists the firmware/NVRAM pairs it can load (paths relative to
// /usr/share/firmware/wifi/) and wifiFirmwareLoader (launchd KeepAlive SuccessfulExit=false, RunAtLoad) uploads the
// first pair whose files exist, then exits 0. Without it the loader exits 1 and launchd respawns it every 10 s for
// the whole run. Built from the rootfs: every .bin (not -wapi.bin) or .trx with every .txt in the same directory.
static std::string requested_files(const std::string& root) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::path(root) / "usr/share/firmware/wifi";
    std::vector<std::pair<std::string, fs::path>> dirs = {{"", base}};
    for (auto& e : fs::directory_iterator(base, ec)) if (e.is_directory(ec)) dirs.push_back({e.path().filename().string() + "/", e.path()});
    std::string arr;
    for (auto& [pre, d] : dirs) {
        std::vector<std::string> bins, txts;
        for (auto& e : fs::directory_iterator(d, ec)) {
            if (!e.is_regular_file(ec)) continue;
            const std::string n = e.path().filename().string();
            auto ends = [&](const char* x) { size_t l = strlen(x); return n.size() > l && n.compare(n.size() - l, l, x) == 0; };
            if ((ends(".bin") && !ends("-wapi.bin")) || ends(".trx")) bins.push_back(n);
            else if (ends(".txt")) txts.push_back(n);
        }
        std::sort(bins.begin(), bins.end());
        std::sort(txts.begin(), txts.end());
        for (auto& b : bins)
            for (auto& t : txts)
                arr += "<dict><key>Firmware</key><string>" + pre + b + "</string><key>NVRAM</key><string>" + pre + t + "</string></dict>";
    }
    return arr.empty() ? "" : "<key>RequestedFiles</key><array>" + arr + "</array>";
}

void register_iokit(const std::string& root) {
    using kern::iokit::register_service;
    auto num = [](long long v, int bits = 32) { return "<integer size=\"" + std::to_string(bits) + "\">" + std::to_string(v) + "</integer>"; };
    std::string mac = "<data>" + b64(kMac, 6) + "</data>";
    std::string ctl = "<dict>";
    ctl += "<key>IOMACAddress</key>" + mac;
    ctl += "<key>IOLinkStatus</key>" + num(3);
    ctl += "<key>IOLinkSpeed</key>" + num(54000000, 64);
    ctl += "<key>IOActiveMedium</key><string>00000080</string><key>IOSelectedMedium</key><string>00000080</string>";
    ctl += "<key>IOVendor</key><string>Broadcom</string><key>IOModel</key><string>BCM4329</string>";
    ctl += "<key>IOMaxPacketSize</key>" + num(1518) + "<key>IOMinPacketSize</key>" + num(64);
    ctl += "<key>IOFeatures</key>" + num(0);
    ctl += "<key>IO80211Locale</key><string>FCC</string><key>IO80211CountryCode</key><string>US</string>";
    ctl += "<key>IOBuiltin</key><true/>";
    ctl += requested_files(root);
    ctl += "</dict>";
    register_service("AppleBCMWLANCore", {"AppleBCMWLANCore", "AppleBCMWLAN", "IO80211Controller", "IOEthernetController", "IONetworkController"}, ctl);
    std::string ifx = "<dict>";
    ifx += "<key>BSD Name</key><string>en0</string>";
    ifx += "<key>IOInterfaceName</key><string>en</string><key>IOInterfaceNamePrefix</key><string>en</string>";
    ifx += "<key>IOInterfaceUnit</key>" + num(0);
    ifx += "<key>IOInterfaceType</key>" + num(6);
    ifx += "<key>IOInterfaceFlags</key>" + num(0x8863);
    ifx += "<key>IOInterfaceExtraFlags</key>" + num(0);
    ifx += "<key>IOMaxTransferUnit</key>" + num(1500);
    ifx += "<key>IOMediaAddressLength</key>" + num(6) + "<key>IOMediaHeaderLength</key>" + num(14);
    ifx += "<key>IOBuiltin</key><true/><key>IOPrimaryInterface</key><true/><key>IOInterfaceState</key>" + num(3);
    ifx += "<key>IOLocation</key><string></string>";
    ifx += "<key>IOMACAddress</key>" + mac;
    ifx += "</dict>";
    register_service("AppleBCMWLANCore/en0", {"AppleBCMWLANSkywalkInterface", "IO80211Interface", "IOEthernetInterface", "IONetworkInterface"}, ifx);
}

}  // namespace

// ------------------------------------------------------------------------------------------------
// IONetworkStack: configd's InterfaceNamer waits for it (IOServiceOpen, then naming requests for
// unnamed interfaces) before it publishes Plugin:InterfaceNamer *QUIET*. SCNetworkInterfaceCopyAll
// (Settings > General > About, Network) blocks until that key exists, so this is needed with
// networking on or off. Our interfaces already carry their units, so every request just succeeds.
struct StackClient : kern::iokit::UserClient {
    int externalMethod(uint32_t, const uint64_t*, uint32_t, const void*, size_t, uint64_t*, uint32_t* nso, void*, size_t* sso) override {
        if (nso) *nso = 0;
        if (sso) *sso = 0;
        return 0;
    }
};

void setup(const std::string& overlay, const std::string& root, bool trace) {
    Config& c = config();
    kern::iokit::register_service("IONetworkStack", {"IONetworkStack"}, "<dict></dict>");
    kern::iokit::register_user_client("IONetworkStack", [](const std::string&, uint32_t) { return std::make_unique<StackClient>(); });
    c.trace = trace || getenv("IOSUSER_NET_TRACE");
    wifi::register_amfi();
    if (!c.enabled) { fprintf(stderr, "ios-user: networking off\n"); return; }
    if (const char* e = getenv("IOSUSER_NET_DNS")) {   // comma-separated
        c.dns.clear();
        std::string s = e;
        for (size_t p = 0; p <= s.size();) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); if (q > p) c.dns.push_back(s.substr(p, q - p)); p = q + 1; }
    }
    // Test hook: seed the guest with these (comma-separated) instead, as a guest booted on an older network would
    // be; queries to them follow the host's servers (dns_follow_init).
    if (const char* e = getenv("IOSUSER_NET_GUEST_DNS"); e && c.dns.empty()) {
        std::string s = e;
        for (size_t p = 0; p <= s.size();) { size_t q = s.find(',', p); if (q == std::string::npos) q = s.size(); if (q > p) c.dns.push_back(s.substr(p, q - p)); p = q + 1; }
    }
    if (c.dns.empty()) c.dns = host_dns();
    dns_follow_init();
    reseed(overlay);
    register_iokit(root);
    wifi::register_iokit();
    std::string d;
    for (auto& x : c.dns) d += (d.empty() ? "" : ",") + x;
    fprintf(stderr, "ios-user: networking on: en0 %s/%s via host sockets, router %s, dns %s, Wi-Fi \"%s\"\n",
            ip(c.addr).c_str(), ip(c.mask).c_str(), ip(c.router).c_str(), d.c_str(), c.ssid.c_str());
}

void reseed(const std::string& overlay) {
    if (!config().enabled || overlay.empty()) return;
    seed_preferences(overlay);
    if (config().known_network) seed_known_network(overlay);
}

std::vector<uint8_t> route_sysctl(int af, int op, int arg) {
    Buf b;
    auto ifs = interfaces();
    if (op == 3) {   // NET_RT_IFLIST: RTM_IFINFO + link address, then RTM_NEWADDR per address
        for (auto& i : ifs) {
            if (arg != 0 && arg != i.index) continue;
            size_t s = b.v.size();
            b.u16(0); b.u8(RTM_VERSION); b.u8(0xe /* RTM_IFINFO */);
            b.u32(RTA_IFP); b.u32(i.flags); b.u16(i.index); b.u16(0);
            if_data(b, i);
            b.sdl(i);
            end_msg(b, s);
            if (af == 0 || af == AF_INET) {
                s = b.v.size();
                // xnu reports ifa_dstaddr as RTA_BRD; for loopback in_ifinit() makes it the address itself, so getifaddrs()
                // gives lo0 a non-NULL ifa_dstaddr. configd's interface log derefs it unconditionally.
                uint32_t brd = i.brd ? i.brd : (i.type == 0x18 /* IFT_LOOP */ ? i.addr : 0);
                int addrs = RTA_NETMASK | RTA_IFA | (brd ? 0x80 /* RTA_BRD */ : 0);
                b.u16(0); b.u8(RTM_VERSION); b.u8(0xc /* RTM_NEWADDR */);
                b.u32(addrs); b.u32(i.flags); b.u16(i.index); b.u16(0); b.u32(0 /* metric */);
                b.sin(i.mask);
                b.sin(i.addr);
                if (brd) b.sin(brd);
                end_msg(b, s);
            }
        }
        return b.v;
    }
    if (op == 1 || op == 2) {   // NET_RT_DUMP / NET_RT_FLAGS (arg = flags mask)
        if (af != 0 && af != AF_INET) return b.v;
        for (auto& r : routes(ifs)) {
            if (op == 2 && arg && !(r.flags & arg)) continue;
            put_route(b, r, 4 /* RTM_GET */, 0, 0, false);
        }
        return b.v;
    }
    return b.v;
}

bool socket_hook(kern::Kernel& k, int domain, int type, int proto, kern::Ret& r) {
    // Not gated on --net: XNU always has PF_ROUTE and PF_SYSTEM. With networking off they serve lo0
    // only. configd's KernelEventMonitor CFReleases its store (without clearing it) when the event
    // socket fails, then prime() uses the freed store.
    if (domain != 17 /* PF_ROUTE */ && domain != 32 /* PF_SYSTEM */) return false;
    if (domain == 32 && proto != 1 /* SYSPROTO_EVENT */ && proto != 2 /* SYSPROTO_CONTROL */) { r = kern::Ret::fail(EPROTONOSUPPORT); return true; }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) { r = kern::Ret::fail(errno); return true; }
    int big = 256 * 1024;
    setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    auto e = std::make_shared<Emu>();
    e->kind = domain == 17 ? kRoute : proto == 2 ? kCtl : kSystem;
    e->peer = sv[1];
    g_emulated++;
    if (e->kind == kSystem) {
        std::lock_guard<std::mutex> g(g_kev_mu);
        g_kev_socks.erase(std::remove_if(g_kev_socks.begin(), g_kev_socks.end(), [](auto& w) { return w.expired(); }), g_kev_socks.end());
        g_kev_socks.push_back(e);
    }
    int gfd = k.new_fd(sv[0]);
    if (auto f = k.task().fds.get(gfd)) f->net = e;
    if (config().trace) fprintf(stderr, "[net] %d socket(%s) emulated = %d\n", k.task().pid, domain == 17 ? "PF_ROUTE" : proto == 2 ? "PF_SYSTEM control" : "PF_SYSTEM", gfd);
    r = kern::Ret::ok(gfd);
    return true;
}

bool open_hook(kern::Kernel& k, const std::string& path, int flags, kern::Ret& r) {
    bool status = config().known_network && path == std::string("/dev/") + kWifiStatusDev;
    if (!enabled() || (path.compare(0, 8, "/dev/bpf") != 0 && !status)) return false;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) { r = kern::Ret::fail(errno); return true; }
    fcntl(sv[1], F_SETFD, FD_CLOEXEC);
    auto e = std::make_shared<Emu>();
    e->kind = status ? kStatus : kBpf;
    e->peer = sv[1];
    g_emulated++;
    if (status) {
        std::lock_guard<std::mutex> g(g_kev_mu);
        g_kev_socks.push_back(e);
    }
    int gfd = k.new_fd(sv[0], (flags & 0x1000000) != 0 /* O_CLOEXEC */);
    if (auto f = k.task().fds.get(gfd)) f->net = e;
    if (config().trace) fprintf(stderr, "[net] %d open %s emulated = %d\n", k.task().pid, path.c_str(), gfd);
    r = kern::Ret::ok(gfd);
    return true;
}

bool ioctl_hook(kern::Kernel& k, kern::HostFile& f, uint32_t req, uint32_t arg, kern::Ret& r) {
    uint8_t group = (req >> 8) & 0xff;
    uint32_t len = (req >> 16) & 0x1fff;
    bool out = req & 0x40000000;   // IOC_OUT (kernel writes back)
    if (group == 'B' && f.net && ((Emu*)f.net.get())->kind == kBpf) {   // bpf: BIOCSETIF, BIOCSETF, BIOCIMMEDIATE ... accepted
        if (out && arg && len) {
            std::vector<uint8_t> z(len, 0);
            uint32_t nr = req & 0xff, v = 0;
            if (nr == 102) v = 4096;                  // BIOCGBLEN / BIOCSBLEN: buffer size
            else if (nr == 106) v = 1;                // BIOCGDLT: DLT_EN10MB
            else if (nr == 113) v = 1 | (1 << 16);    // BIOCVERSION 1.1
            else if (nr == 107) memcpy(z.data(), "en0", 3);   // BIOCGETIF
            if (nr != 107 && len >= 4) memcpy(z.data(), &v, 4);
            k.mem().write(arg, z.data(), len);
        }
        if (config().trace) fprintf(stderr, "[net] %d bpf ioctl 0x%08x\n", k.task().pid, req);
        r = kern::Ret::ok(0);
        return true;
    }
    if (group == 'N' && f.net && ((Emu*)f.net.get())->kind == kCtl) {
        // CTLIOCGINFO _IOWR('N', 3, struct ctl_info {u32 ctl_id; char ctl_name[96]}): name -> id.
        if (req != 0xc0644e03 || !arg) { r = kern::Ret::fail(EINVAL); return true; }
        char name[97] = {};
        k.mem().read(arg + 4, name, 96);
        if (strcmp(name, kNstatName) != 0) {
            // Logged once per name. com.apple.netsrc (libsystem_info address sorting) is not in
            // xnu-2050; clients fall back without it.
            static std::mutex mu;
            static std::set<std::string> seen;
            bool first;
            { std::lock_guard<std::mutex> g(mu); first = seen.insert(name).second; }
            if (first || config().trace) fprintf(stderr, "[net] %d CTLIOCGINFO \"%s\": no such kernel control -> ENOENT\n", k.task().pid, name);
            r = kern::Ret::fail(ENOENT);
            return true;
        }
        k.mem().w32(arg, kNstatId);
        r = kern::Ret::ok(0);
        return true;
    }
    if (group == 'e') {            // kernel event socket: SIOCGKEVID / SIOCSKEVFILT / SIOCGKEVFILT / SIOCGKEVVENDOR
        if (!enabled() && !f.net) return false;
        Emu* e = f.net ? (Emu*)f.net.get() : nullptr;
        uint32_t nr = req & 0xff;
        if (nr == 2 && e && arg) {   // SIOCSKEVFILT kev_request {vendor, class, subclass}
            k.mem().read(arg, e->kev, 12);
            if (config().trace) fprintf(stderr, "[net] %d SIOCSKEVFILT vendor %u class %u subclass %u\n", k.task().pid, e->kev[0], e->kev[1], e->kev[2]);
        } else if (nr == 3 && e && arg) {   // SIOCGKEVFILT
            k.mem().write(arg, e->kev, 12);
        } else if (nr == 4 && arg) {        // SIOCGKEVVENDOR {u32 code; char string[200]}: "com.apple" = KEV_VENDOR_APPLE
            char vs[201] = {};
            k.mem().read(arg + 4, vs, 200);
            k.mem().w32(arg, strcmp(vs, "com.apple") == 0 ? 1 : 1000);
        } else if (out && len >= 4 && arg) {   // SIOCGKEVID
            std::vector<uint8_t> z(len, 0);
            k.mem().write(arg, z.data(), len);
        }
        r = kern::Ret::ok(0);
        return true;
    }
    if (group != 'i' || !arg) return false;
    char name[17] = {};
    k.mem().read(arg, name, 16);
    uint32_t nr = req & 0xff;
    if (nr == 200 || nr == 201) {   // SIOCSA80211 / SIOCGA80211
        if (!enabled()) { r = kern::Ret::fail(ENXIO); return true; }
        r = wifi::ioctl80211(k, name, nr == 201, arg);
        return true;
    }
    if (req == 0xc0086924) {   // SIOCGIFCONF {int len; char* buf}: one 32-byte ifreq per IPv4 address
        uint32_t cap = rd32(k, arg), buf = rd32(k, arg + 4), used = 0;
        for (auto& i : interfaces()) {
            if (used + 32 > cap) break;
            uint8_t ent[32] = {};
            memcpy(ent, i.name, strlen(i.name));
            put_sin(ent + 16, i.addr);
            k.mem().write(buf + used, ent, 32);
            used += 32;
        }
        k.mem().w32(arg, used);
        r = kern::Ret::ok(0);
        return true;
    }
    Ifc ifc;
    const Ifc* i = find_ifc(name, ifc) ? &ifc : nullptr;
    if (!i) {
        if (config().trace) fprintf(stderr, "[net] %d ioctl 0x%08x on unknown interface \"%s\" -> ENXIO\n", k.task().pid, req, name);
        r = kern::Ret::fail(ENXIO);
        return true;
    }
    uint8_t u[16] = {};   // ifreq union (offset 16)
    auto reply = [&](const void* p, size_t n) { k.mem().write(arg + 16, p, n); r = kern::Ret::ok(0); };
    switch (req) {
    case 0xc0206911: { int16_t fl = (int16_t)i->flags; reply(&fl, 2); break; }            // SIOCGIFFLAGS
    case 0xc0206921: put_sin(u, i->addr); reply(u, 16); break;                             // SIOCGIFADDR
    case 0xc0206925: put_sin(u, i->mask); reply(u, 16); break;                             // SIOCGIFNETMASK
    case 0xc0206923:                                                                       // SIOCGIFBRDADDR
        if (!i->brd) { r = kern::Ret::fail(EINVAL); break; }
        put_sin(u, i->brd); reply(u, 16); break;
    case 0xc0206922: put_sin(u, i->addr); reply(u, 16); break;                             // SIOCGIFDSTADDR
    case 0xc0206917: { int32_t m = 0; reply(&m, 4); break; }                               // SIOCGIFMETRIC
    case 0xc0206933: { int32_t m = (int32_t)i->mtu; reply(&m, 4); break; }                  // SIOCGIFMTU
    case 0xc0206935: { int32_t m = 0; reply(&m, 4); break; }                               // SIOCGIFPHYS
    case 0xc0206944: { int32_t m[3] = {(int32_t)i->mtu, 72, (int32_t)i->mtu}; reply(m, 12); break; }  // SIOCGIFDEVMTU
    case 0xc0286938:                                                                       // SIOCGIFMEDIA (ifmediareq)
    case 0xc02c6938: {   // SIOCGIFMEDIA64 (LP64 ifmediareq: 44 bytes, ulist is a u64 at 36). Unhandled, 64-bit
                         // wifid read no active media and never brought en0 up: Wi-Fi Off, MobileGestalt waits.
        if (!i->has_mac) { r = kern::Ret::fail(EINVAL); break; }
        int32_t cur = 0x80 /* IFM_IEEE80211 | IFM_AUTO */;
        uint32_t ulist = req == 0xc02c6938 ? (uint32_t)kern::abi64::win(k.mem().r64(arg + 36)) : rd32(k, arg + 36), cnt = rd32(k, arg + 32);
        int32_t m[5] = {cur, 0, 3 /* IFM_AVALID | IFM_ACTIVE */, cur, 1};
        k.mem().write(arg + 16, m, 20);
        if (ulist && (int32_t)cnt > 0) k.mem().w32(ulist, (uint32_t)cur);
        r = kern::Ret::ok(0);
        break;
    }
    default:
        // Set requests (SIOCSIFFLAGS, SIOCAIFADDR, SIOCDIFADDR, SIOCSIFMTU) and the in/out commands
        // that are really actions (SIOCPROTOATTACH(_IN6), SIOCPROTODETACH_IN6, SIOCLL_START/STOP,
        // SIOCAUTOCONF_*) or zero-valued gets (SIOCGIFWAKEFLAGS): accepted, the buffer left as is.
        if (config().trace) fprintf(stderr, "[net] %d ioctl 0x%08x (%s) accepted\n", k.task().pid, req, name);
        if (req == 0xc0206988) { int32_t z = 0; k.mem().write(arg + 16, &z, 4); }   // SIOCGIFWAKEFLAGS: none
        r = kern::Ret::ok(0);
    }
    return true;
}

void post_kev(uint32_t vendor, uint32_t cls, uint32_t subcls, uint32_t code, const void* data, size_t n) {
    // kern_event_msg {total_size, vendor_code, kev_class, kev_subclass, id, event_code, data...}
    static std::atomic<uint32_t> id{1};
    std::vector<uint8_t> m(24 + ((n + 3) & ~size_t(3)), 0);
    uint32_t h[6] = {(uint32_t)m.size(), vendor, cls, subcls, id++, code};
    memcpy(m.data(), h, 24);
    if (n) memcpy(m.data() + 24, data, n);
    std::lock_guard<std::mutex> g(g_kev_mu);
    int sent = 0;
    for (auto& w : g_kev_socks) {
        auto e = w.lock();
        if (!e) continue;
        if (e->kind != kSystem) continue;
        if ((e->kev[0] && e->kev[0] != vendor) || (e->kev[1] && e->kev[1] != cls) || (e->kev[2] && e->kev[2] != subcls)) continue;
        if (send(e->peer, m.data(), m.size(), MSG_DONTWAIT) > 0) sent++;
    }
    if (config().trace) fprintf(stderr, "[net] kernel event vendor %u class %u subclass %u code %u -> %d sockets\n", vendor, cls, subcls, code, sent);
}

void post_wifi_status(uint32_t type, const void* data, size_t n) {
    std::vector<uint8_t> m;
    if (config().status_bitmask) {   // 1.x Apple80211 _readStreamCallback reads 2 bytes: bit n-1 set = event n
        uint16_t bits = type >= 1 && type <= 16 ? (uint16_t)(1u << (type - 1)) : 0;
        m.assign((uint8_t*)&bits, (uint8_t*)&bits + 2);
    } else {
        m.assign(8 + n, 0);
        uint32_t h[2] = {type, (uint32_t)n};
        memcpy(m.data(), h, 8);
        if (n) memcpy(m.data() + 8, data, n);
    }
    std::lock_guard<std::mutex> g(g_kev_mu);
    int sent = 0;
    for (auto& w : g_kev_socks) {
        auto e = w.lock();
        if (e && e->kind == kStatus && send(e->peer, m.data(), m.size(), MSG_DONTWAIT) > 0) sent++;
    }
    if (config().trace) fprintf(stderr, "[net] wifi status event %u -> %d devices\n", type, sent);
}

bool connect_hook(kern::Kernel& k, uint32_t gfd, const void* sa, unsigned len, kern::Ret& r) {
    if (g_emulated.load(std::memory_order_relaxed) == 0) return false;
    auto f = k.task().fds.get((int)gfd);
    if (!f || !f->net || ((Emu*)f->net.get())->kind != kCtl) return false;
    auto* e = (Emu*)f->net.get();
    // sockaddr_ctl {u8 sc_len, sc_family; u16 ss_sysaddr (AF_SYS_CONTROL 2); u32 sc_id, sc_unit; ...}
    // (xnu ctl_connect: unknown id ENOENT, already connected EISCONN).
    const uint8_t* p = (const uint8_t*)sa;
    uint32_t id = 0;
    if (len < 12 || p[1] != 32) { r = kern::Ret::fail(EINVAL); return true; }
    memcpy(&id, p + 4, 4);
    if (e->connected) { r = kern::Ret::fail(EISCONN); return true; }
    if (id != kNstatId) { r = kern::Ret::fail(ENOENT); return true; }
    e->connected = true;
    if (config().trace) fprintf(stderr, "[net] %d connect %s\n", k.task().pid, kNstatName);
    r = kern::Ret::ok(0);
    return true;
}

bool write_hook(kern::Kernel& k, uint32_t gfd, uint32_t buf, uint32_t len, kern::Ret& r) {
    if (g_emulated.load(std::memory_order_relaxed) == 0) return false;
    auto f = k.task().fds.get((int)gfd);
    if (!f || !f->net) return false;
    auto* e = (Emu*)f->net.get();
    if (e->kind == kRoute) {
        // The kernel answers inside write(): the reply is queued on this socket before write returns
        // (SCNetworkReachability reads it non-blocking right after).
        std::vector<uint8_t> req(len);
        if (len) k.mem().read(buf, req.data(), len);
        auto out = route_reply(req.data(), req.size());
        // XNU route_output stamps rtm_pid with the writer's pid; IPConfiguration (iOS 3) reads until it
        // sees a reply with its own pid and seq.
        if (out.size() >= kRtHdr) { int32_t pid = k.task().pid; memcpy(out.data() + 16, &pid, 4); }
        if (!out.empty()) (void)!send(e->peer, out.data(), out.size(), MSG_DONTWAIT);
    } else if (e->kind == kBpf && len) {
        std::vector<uint8_t> pkt(len);
        k.mem().read(buf, pkt.data(), len);
        bpf_write(e, pkt.data(), len);
    } else if (e->kind == kCtl) {
        if (!e->connected) { r = kern::Ret::fail(ENOTCONN); return true; }
        std::vector<uint8_t> req(len);
        if (len) k.mem().read(buf, req.data(), len);
        nstat_send(e, req.data(), len);
    }
    r = kern::Ret::ok(len);
    return true;
}

void rewrite_bind(void* sa, unsigned len) {
    if (!enabled() || len < 8) return;
    uint8_t* p = (uint8_t*)sa;
    if (p[1] != AF_INET) return;
    uint32_t be;
    memcpy(&be, p + 4, 4);
    if (ntohl(be) == config().addr) { be = 0; memcpy(p + 4, &be, 4); }
}

// --- DNS servers follow the host ---------------------------------------------------------------
//
// The guest's Wi-Fi service is seeded once with the host's DNS servers at boot (setup), but the host's
// network can change under a running guest (another Wi-Fi, mobile data, a VPN such as Tailscale on or
// off), and the old servers may no longer answer: every guest lookup then hangs. So queries to the
// servers the guest was given (UDP/TCP port 53) go to the host's current ones (same slot, wrapping),
// and answers from those come back with the address the guest asked (mDNSResponder drops an answer
// whose source is not the server it queried). Identity while the host's list is unchanged. The host
// list is re-read at most every 5 s from a query, and at once on network_resume. IOSUSER_NET_DNS
// (fixed servers) turns it off.
namespace {
std::mutex g_follow_mu;
std::vector<uint32_t> g_guest_dns, g_cur_dns;   // host order
std::chrono::steady_clock::time_point g_dns_checked;
bool g_follow = false;

std::vector<uint32_t> v4_list(const std::vector<std::string>& v) {
    std::vector<uint32_t> o;
    for (auto& s : v) { in_addr a; if (inet_pton(AF_INET, s.c_str(), &a) == 1) o.push_back(ntohl(a.s_addr)); }
    return o;
}
std::string list_str(const std::vector<uint32_t>& v) {
    std::string s;
    for (uint32_t a : v) s += (s.empty() ? "" : ",") + ip(a);
    return s;
}
void refresh_dns_locked(bool force) {
    auto now = std::chrono::steady_clock::now();
    if (!force && now - g_dns_checked < std::chrono::seconds(5)) return;
    g_dns_checked = now;
    std::vector<uint32_t> cur = v4_list(host_dns());
    if (cur.empty() || cur == g_cur_dns) return;
    fprintf(stderr, "[net] host DNS now %s (was %s; guest asks %s)\n", list_str(cur).c_str(), list_str(g_cur_dns).c_str(), list_str(g_guest_dns).c_str());
    g_cur_dns = std::move(cur);
}
bool port53(const uint8_t* p) { return p[2] == 0 && p[3] == 53; }
}  // namespace

void dns_follow_init() {
    std::lock_guard<std::mutex> g(g_follow_mu);
    g_guest_dns = v4_list(config().dns);
    g_cur_dns = g_guest_dns;
    g_dns_checked = getenv("IOSUSER_NET_GUEST_DNS") ? std::chrono::steady_clock::time_point{} : std::chrono::steady_clock::now();
    g_follow = !getenv("IOSUSER_NET_DNS") && !g_guest_dns.empty();
}

void rewrite_from(void* sa, unsigned len) {
    if (!enabled() || len < 8) return;
    uint8_t* p = (uint8_t*)sa;
    if (p[1] != AF_INET || !port53(p)) return;
    uint32_t be;
    memcpy(&be, p + 4, 4);
    const uint32_t a = ntohl(be);
    std::lock_guard<std::mutex> g(g_follow_mu);
    if (!g_follow || g_cur_dns == g_guest_dns) return;
    if (std::find(g_guest_dns.begin(), g_guest_dns.end(), a) != g_guest_dns.end()) return;
    auto it = std::find(g_cur_dns.begin(), g_cur_dns.end(), a);
    if (it == g_cur_dns.end()) return;
    be = htonl(g_guest_dns[(size_t)(it - g_cur_dns.begin()) % g_guest_dns.size()]);
    memcpy(p + 4, &be, 4);
}

void rewrite_connect(void* sa, unsigned len) {
    if (!enabled() || len < 8) return;
    uint8_t* p = (uint8_t*)sa;
    if (p[1] != AF_INET) return;
    uint32_t be;
    memcpy(&be, p + 4, 4);
    if (port53(p)) {   // a DNS server the guest was given -> the host's current one in that slot
        std::lock_guard<std::mutex> g(g_follow_mu);
        if (g_follow) {
            refresh_dns_locked(false);
            auto it = std::find(g_guest_dns.begin(), g_guest_dns.end(), ntohl(be));
            if (it != g_guest_dns.end()) {
                if (g_cur_dns != g_guest_dns) {
                    be = htonl(g_cur_dns[(size_t)(it - g_guest_dns.begin()) % g_cur_dns.size()]);
                    memcpy(p + 4, &be, 4);
                }
                return;
            }
        }
    }
    if (ntohl(be) == config().addr) { be = htonl(0x7f000001); memcpy(p + 4, &be, 4); }
    else if (ntohl(be) == weather::kAddr) {   // Weather's YQL host -> the stand-in server (weather.h)
        uint16_t port = weather::port();
        if (!port) return;
        be = htonl(0x7f000001);
        memcpy(p + 4, &be, 4);
        p[2] = (uint8_t)(port >> 8);
        p[3] = (uint8_t)port;
    } else if (ntohl(be) == siri::kAddr) {   // Siri's ACE host -> the stand-in server (siri.h), any port
        uint16_t port = siri::port();
        if (!port) return;
        be = htonl(0x7f000001);
        memcpy(p + 4, &be, 4);
        p[2] = (uint8_t)(port >> 8);
        p[3] = (uint8_t)port;
    }
}

void rewrite_local(void* sa, unsigned len) {
    if (!enabled() || len < 8) return;
    uint8_t* p = (uint8_t*)sa;
    if (p[1] != AF_INET) return;
    uint32_t be;
    memcpy(&be, p + 4, 4);
    uint32_t a = ntohl(be);
    if (a == 0 || (a >> 24) == 127) return;
    be = htonl(config().addr);
    memcpy(p + 4, &be, 4);
}

// --- DNS policy and connection log ------------------------------------------------------------
//
// The guest resolves through mDNSResponder, which sends UDP queries to the DNS servers in the
// seeded Wi-Fi service and reads the answers with recvmsg. Answers pass through here on their way
// into guest memory. For names in the update list the answer is rewritten to NXDOMAIN (header kept,
// RCODE 3, no records), as a device whose resolver cannot find the host: the source address is the
// real server, so mDNSResponder takes it. Why: with Wi-Fi up, iOS 6 checks mesu.apple.com for an
// OTA, downloads the iOS 7.1.2 update (1.19 GB zip from appldnld.apple.com) with itunesstored and
// unzips it (2.1 GB) with mobileassetd, starting ~150 s after boot, which costs 1-2 host cores
// while a game runs. PURPLISH_NET_BLOCK_UPDATES=0 (Mac: IOSUSER_NET_BLOCK_UPDATES=0) lets them
// through. PURPLISH_NET_LOG=1 (Mac: IOSUSER_NET_LOG=1, or IOSUSER_NET_TRACE) logs every answer and
// every outbound connect with the name the address came from.
namespace {
bool env_flag(const char* a, const char* b, bool dflt) {
    const char* e = getenv(a);
    if (!e) e = getenv(b);
    return e ? atoi(e) != 0 : dflt;
}
bool log_on() {
    static const bool on = env_flag("PURPLISH_NET_LOG", "IOSUSER_NET_LOG", false);
    return on || config().trace;
}
bool block_updates() {
    static const bool on = env_flag("PURPLISH_NET_BLOCK_UPDATES", "IOSUSER_NET_BLOCK_UPDATES", true);
    return on;
}
// Apple OTA / asset catalog and download hosts (a name matches itself and its subdomains).
const char* const kUpdateHosts[] = {
    "mesu.apple.com",        // MobileAsset catalogs (com_apple_MobileAsset_SoftwareUpdate*.xml)
    "appldnld.apple.com",    // OTA and asset payloads
    "appldnld.apple.com.edgesuite.net",
    "updates-http.cdn-apple.com",
    "updates.cdn-apple.com",
};
bool is_update_host(const std::string& n) {
    for (const char* h : kUpdateHosts) {
        size_t l = strlen(h);
        if (n.size() == l ? n == h : (n.size() > l && n.compare(n.size() - l, l, h) == 0 && n[n.size() - l - 1] == '.')) return true;
    }
    return false;
}
std::mutex g_dns_mu;
std::vector<std::pair<uint32_t, std::string>> g_dns_names;   // A answers: address (host order) -> name, newest last
std::atomic<uint64_t> g_dns_blocked{0};

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
// Name at off (labels, compression pointers followed), lowercase dotted. Returns the offset just past
// the name in place (not past a pointer target), or 0 on a malformed name.
size_t dns_name(const uint8_t* p, size_t n, size_t off, std::string* out) {
    size_t end = 0;
    for (int hops = 0; off < n && hops < 32;) {
        uint8_t c = p[off];
        if (c == 0) return end ? end : off + 1;
        if ((c & 0xc0) == 0xc0) {
            if (off + 1 >= n) return 0;
            if (!end) end = off + 2;
            off = ((c & 0x3f) << 8) | p[off + 1];
            hops++;
            continue;
        }
        if (off + 1 + c > n) return 0;
        if (out) {
            if (!out->empty()) out->push_back('.');
            for (size_t i = 0; i < c; i++) out->push_back((char)tolower(p[off + 1 + i]));
        }
        off += 1 + c;
    }
    return 0;
}
}  // namespace

namespace weather {
bool is_host(const std::string& n) {
    static const bool stocks = env_flag("PURPLISH_STOCKS", "IOSUSER_STOCKS", true);
    static const bool maps = env_flag("PURPLISH_MAPS", "IOSUSER_MAPS", true);
    return n == "apple-mobile.query.yahooapis.com" || (stocks && n == "iphone-wu.apple.com") ||   // Weather YQL, Stocks dgw
           (maps && n == "gspa21.ls.apple.com");                                                  // Maps manifest + tiles
}
bool enabled() {
    static const bool on = env_flag("PURPLISH_WEATHER", "IOSUSER_WEATHER", true);
    return on;
}
#if !defined(__APPLE__)
uint16_t port() {   // no in-process server off Apple hosts (weather.mm): only an external one
    const char* e = getenv("PURPLISH_WEATHER_PORT");
    return e ? (uint16_t)atoi(e) : 0;
}
#endif
}  // namespace weather

namespace siri {
bool is_host(const std::string& n) { return n == "guzzoni.apple.com"; }
bool enabled() {
    static const bool on = env_flag("PURPLISH_SIRI", "IOSUSER_SIRI", true);
    return on;
}
#if !defined(__APPLE__)
uint16_t port() { return 0; }   // no in-process server off Apple hosts (siri.mm)
#endif
}  // namespace siri

size_t dns_reply(int pid, uint8_t* p, size_t n, size_t cap, const void* from, unsigned fromlen) {
    if (!enabled() || !from || fromlen < 8 || n < 12) return n;
    const uint8_t* sa = (const uint8_t*)from;
    if ((sa[1] != AF_INET && sa[1] != AF_INET6) || be16(sa + 2) != 53) return n;
    const bool lg = log_on(), blk = block_updates(), wx = weather::enabled(), sr = siri::enabled();
    if (!lg && !blk && !wx && !sr) return n;
    if (!(p[2] & 0x80) || be16(p + 4) != 1) return n;   // an answer with one question
    std::string name;
    size_t q = dns_name(p, n, 12, &name);
    if (!q || q + 4 > n) return n;
    const uint16_t qtype = be16(p + q);
    const size_t qend = q + 4;
    if (blk && is_update_host(name)) {
        p[2] = (uint8_t)(0x80 | (p[2] & 0x79));   // QR, opcode and RD kept; AA, TC off
        p[3] = (uint8_t)((p[3] & 0x80) | 3);      // RA kept, RCODE 3 = NXDOMAIN
        memset(p + 6, 0, 6);                      // no answer, authority or additional records
        uint64_t c = ++g_dns_blocked;
        if (lg || c <= 3) fprintf(stderr, "[net] dns %d %s type %u -> NXDOMAIN (update host blocked, %llu so far)\n", pid, name.c_str(), qtype, (unsigned long long)c);
        return qend;
    }
    // Dead hosts with a stand-in: Weather's YQL (and Stocks, Maps), Siri's ACE host.
    uint32_t standin = 0;
    const char* what = nullptr;
    if ((qtype == 1 || qtype == 28) && be16(p + q + 2) == 1) {
        if (wx && weather::is_host(name) && weather::port()) standin = weather::kAddr, what = "weather";
        else if (sr && siri::is_host(name) && siri::port()) standin = siri::kAddr, what = "siri";
    }
    if (standin) {
        // A -> the stand-in address, AAAA -> no records (NOERROR), whatever the real server said (NXDOMAIN
        // today). Header flags kept, counts and records replaced.
        const size_t need = qend + (qtype == 1 ? 16 : 0);
        if (need > cap) return n;
        p[2] = (uint8_t)(0x80 | (p[2] & 0x79));
        p[3] = (uint8_t)(p[3] & 0x80);            // RCODE 0
        memset(p + 6, 0, 6);
        if (qtype == 1) {
            p[7] = 1;                             // ANCOUNT 1
            const uint8_t rr[16] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4,
                                    (uint8_t)(standin >> 24), (uint8_t)(standin >> 16), (uint8_t)(standin >> 8), (uint8_t)standin};
            memcpy(p + qend, rr, sizeof rr);
        }
        fprintf(stderr, "[net] dns %d %s type %u -> %s stand-in %s\n", pid, name.c_str(), qtype, what, qtype == 1 ? ip(standin).c_str() : "(no AAAA)");
        return need;
    }
    if (!lg) return n;
    std::string ips;
    size_t off = qend;
    for (unsigned i = 0, an = be16(p + 6); i < an && off < n; i++) {
        off = dns_name(p, n, off, nullptr);
        if (!off || off + 10 > n) break;
        uint16_t type = be16(p + off), rdlen = be16(p + off + 8);
        off += 10;
        if (off + rdlen > n) break;
        if (type == 1 && rdlen == 4) {
            uint32_t a = (uint32_t)p[off] << 24 | p[off + 1] << 16 | p[off + 2] << 8 | p[off + 3];
            ips += (ips.empty() ? "" : ",") + ip(a);
            std::lock_guard<std::mutex> g(g_dns_mu);
            g_dns_names.emplace_back(a, name);
            if (g_dns_names.size() > 4096) g_dns_names.erase(g_dns_names.begin(), g_dns_names.begin() + 1024);
        }
        off += rdlen;
    }
    fprintf(stderr, "[net] dns %d %s type %u -> rcode %u, %u answers%s%s\n", pid, name.c_str(), qtype, p[3] & 0xf, be16(p + 6), ips.empty() ? "" : " ", ips.c_str());
    return n;
}

void log_connect(int pid, const void* sa, unsigned len, int r, int err) {
    if (!log_on() || len < 8) return;
    const uint8_t* p = (const uint8_t*)sa;
    if (p[1] != AF_INET && p[1] != AF_INET6) return;
    char addr[64] = "?";
    std::string name;
    if (p[1] == AF_INET) {
        uint32_t be;
        memcpy(&be, p + 4, 4);
        uint32_t a = ntohl(be);
        snprintf(addr, sizeof addr, "%s", ip(a).c_str());
        std::lock_guard<std::mutex> g(g_dns_mu);
        for (auto it = g_dns_names.rbegin(); it != g_dns_names.rend(); ++it)
            if (it->first == a) { name = it->second; break; }
    } else if (len >= 24) {
        inet_ntop(AF_INET6, p + 8, addr, sizeof addr);
    }
    fprintf(stderr, "[net] connect %d %s:%u%s%s -> %s\n", pid, addr, be16(p + 2), name.empty() ? "" : " ", name.c_str(),
            r < 0 && err != EINPROGRESS ? strerror(err) : "ok");
}

// A new UDP socket in place of defunct host fd `hfd` (bound to `ss`): Failed = nothing changed; Unbound = the
// fd now names a fresh socket but the bind failed (port still held); Rebuilt = bound (and reconnected) as before.
// dup2 closes the old file, which takes its host knotes with it (caller re-arms them).
enum class Revive { Failed, Unbound, Rebuilt };
static Revive revive_udp(int hfd, int dom, const sockaddr_storage& ss, socklen_t sl) {
    sockaddr_storage peer{};
    socklen_t pl = sizeof peer;
    bool connected = getpeername(hfd, (sockaddr*)&peer, &pl) == 0;
    int fl = fcntl(hfd, F_GETFL), fdfl = fcntl(hfd, F_GETFD);
    // Options the guest may have set; a defunct socket may refuse to report one: then it keeps the default.
    struct Opt { int level, name, val; bool have; };
    Opt opts[] = {{SOL_SOCKET, SO_REUSEADDR}, {SOL_SOCKET, SO_REUSEPORT}, {SOL_SOCKET, SO_BROADCAST},
                  {SOL_SOCKET, SO_RCVBUF}, {SOL_SOCKET, SO_SNDBUF}, {SOL_SOCKET, SO_NOSIGPIPE}};
    for (auto& o : opts) {
        socklen_t l = sizeof o.val;
        o.have = getsockopt(hfd, o.level, o.name, &o.val, &l) == 0;
    }
    int s = socket(dom, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) return Revive::Failed;
    for (auto& o : opts)
        if (o.have) setsockopt(s, o.level, o.name, &o.val, sizeof o.val);
    if (dup2(s, hfd) < 0) { close(s); return Revive::Failed; }
    close(s);
    if (fl >= 0) fcntl(hfd, F_SETFL, fl);
    if (fdfl >= 0) fcntl(hfd, F_SETFD, fdfl);
    if (bind(hfd, (const sockaddr*)&ss, sl) < 0) {
        fprintf(stderr, "[net] resume: rebind fd %d failed: %s\n", hfd, strerror(errno));
        return Revive::Unbound;
    }
    if (connected) connect(hfd, (const sockaddr*)&peer, pl);
    return Revive::Rebuilt;
}

void network_resume(kern::Kernel& k) {
    if (!enabled()) return;
    {
        std::lock_guard<std::mutex> g(g_follow_mu);
        if (g_follow) refresh_dns_locked(true);
    }
    // iOS defuncts a suspended app's sockets (TN2277): every call on one then fails (EPIPE / ENOTCONN, xnu
    // SOF_DEFUNCT), and its read filter reports EV_EOF forever. Guest daemons are not suspended on a real device,
    // so they do not expect it: mediaserverd's UDP read source (port 3721) then spun its GCD workers at ~85% of
    // a core on the Home screen. A bound UDP socket is rebuilt in place (same host fd, address, peer, flags,
    // options) and the guest's knotes on it registered again. TCP stays defunct: a reset connection looks the
    // same on a device and apps close it. Unbound datagram sockets (port 0) are left alone too: their protocol
    // (UDP or ICMP) cannot be read back.
#ifndef SO_ISDEFUNCT
#define SO_ISDEFUNCT 0x1101   // xnu sys/socket.h (private)
#endif
    int total = 0, revived = 0;
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    for (auto& tp : k.tasks) {
        kern::Task& t = *tp;
        if (t.zombie) continue;
        std::string what;
        int n = 0;
        std::vector<int> rearm;   // host fds rebuilt: knotes go back after fds.mu is dropped
        {
            std::lock_guard<std::mutex> fg(t.fds.mu);
            for (size_t gfd = 0; gfd < t.fds.v.size(); gfd++) {
                auto& f = t.fds.v[gfd].f;
                if (!f || f->fd < 0 || f->net) continue;
                int dom = 0, type = 0, isdef = 0;
                socklen_t l = sizeof dom;
                sockaddr_storage ss{};
                socklen_t sl = sizeof ss;
                if (getsockname(f->fd, (sockaddr*)&ss, &sl) < 0 || (ss.ss_family != AF_INET && ss.ss_family != AF_INET6)) continue;
                dom = ss.ss_family;
                l = sizeof isdef;
                // Debug (IOSUSER_NET_FAKE_DEFUNCT=1): treat every bound UDP socket as defunct, to test the rebuild on a
                // host that never defuncts (macOS).
                static const bool fake = getenv("IOSUSER_NET_FAKE_DEFUNCT") != nullptr;
                if (getsockopt(f->fd, SOL_SOCKET, SO_ISDEFUNCT, &isdef, &l) < 0) continue;
                if (fake && !isdef) {
                    int ty = 0;
                    socklen_t tl = sizeof ty;
                    getsockopt(f->fd, SOL_SOCKET, SO_TYPE, &ty, &tl);
                    isdef = ty == SOCK_DGRAM;
                }
                if (!isdef) continue;
                l = sizeof type;
                getsockopt(f->fd, SOL_SOCKET, SO_TYPE, &type, &l);
                unsigned port = dom == AF_INET ? ntohs(((sockaddr_in*)&ss)->sin_port) : ntohs(((sockaddr_in6*)&ss)->sin6_port);
                const char* fix = "";
                if (type == SOCK_DGRAM && port && std::find(rearm.begin(), rearm.end(), f->fd) == rearm.end()) {
                    Revive r = revive_udp(f->fd, dom, ss, sl);
                    fix = r == Revive::Rebuilt ? " rebuilt" : r == Revive::Unbound ? " rebuilt unbound" : " rebuild failed";
                    if (r != Revive::Failed) { rearm.push_back(f->fd); revived += r == Revive::Rebuilt; }
                }
                char b[64];
                snprintf(b, sizeof b, " fd %zu %s/%u%s", gfd, type == SOCK_DGRAM ? "udp" : type == SOCK_STREAM ? "tcp" : "?", port, fix);
                if (n < 8) what += b;
                n++;
            }
        }
        int knotes = 0;
        for (int h : rearm) knotes += kern::kq_host_fd_replaced(h);
        if (n) fprintf(stderr, "[net] resume: pid %d (%s): %d defunct socket(s):%s%s%s\n", t.pid, t.exe.c_str(), n, what.c_str(), n > 8 ? " ..." : "",
                       rearm.empty() ? "" : (" knotes re-armed " + std::to_string(knotes)).c_str());
        total += n;
    }
    fprintf(stderr, "[net] resume: %d defunct guest socket(s), %d UDP rebuilt\n", total, revived);
}

}  // namespace net
