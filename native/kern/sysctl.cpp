// sysctl(2): an OID tree in the shape of xnu's (bsd/kern/kern_newsysctl.c, kern_sysctl.c, kern_mib.c).
//
// Organisation (to add an oid): everything is registered in build_tree() below. A Node has an id,
// a name, a kind (CTLTYPE_* | CTLFLAG_*), a children map (sorted by id) and, for leaves, a `get`
// (fills the output bytes, returns errno) and optionally a `set`. Helpers: nd() = node, lint()/lquad()/
// lstr()/lstruct() = read-only leaves backed by a lambda (evaluated per call, so profile data and
// live values work), rwint()/rwstr() = writable leaves with their own storage. A node with
// takes_rest (e.g. kern.procargs2) gets the remaining mib components in Ctx::rest. xnu OID_AUTO
// numbers are ours: pick any unused id >= 0x100 (hw 109.. continue after the existing 100..108).
// Introspection ({0,2} next, {0,3} name2oid, {0,4} oidfmt, {0,5} name) is in sysctl_dispatch().
// Unknown mibs and names log one `[sysctl] UNKNOWN` line per distinct mib and return ENOENT.
// Writes: EPERM unless the node has F_WR and a `set` (all callers are root).
#include <sys/sysctl.h>
#include "abi64.h"
#include <sys/time.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "kern/abi64.h"
#include "kern/kernel.h"
#include "profile/profile.h"

namespace kern {

// --- argv/env of each process image, for kern.procargs / kern.procargs2 ---
namespace {
struct ProcArgs { std::string path; std::vector<std::string> argv, envp; };
std::mutex g_args_mu;
std::map<const void*, ProcArgs> g_args;   // keyed by the task's address space (Task::mem)
}  // namespace

// Called from Kernel::load_image (exec / spawn / initial image) with the address space the image is built in.
void sysctl_record_args(const void* mem, const std::string& path, const std::vector<std::string>& argv,
                        const std::vector<std::string>& envp) {
    std::lock_guard<std::mutex> g(g_args_mu);
    g_args[mem] = ProcArgs{path, argv, envp};
}

namespace {

enum : uint32_t {
    T_NODE = 1, T_INT = 2, T_STR = 3, T_QUAD = 4, T_OPAQ = 5,
    F_RD = 0x80000000u, F_WR = 0x40000000u, F_ANY = 0x10000000u, F_MASKED = 0x04000000u, F_LOCKED = 0x00800000u,
};

struct Ctx { Kernel& k; const int* rest; int nrest; };
using Out = std::vector<uint8_t>;
using Get = std::function<int(Ctx&, Out&)>;
using Set = std::function<int(Ctx&, const uint8_t*, size_t)>;

struct Node {
    int id = 0;
    std::string name;
    uint32_t kind = T_NODE;
    std::string fmt = "N";
    std::map<int, std::unique_ptr<Node>> kids;
    Get get;
    Set set;
    bool takes_rest = false;   // handler receives the mib components after this node
    bool dual = false;         // quad that answers with an int when the caller's buffer is 4 bytes (xnu SYSCTL_RETURN)
    Node& add(int i, const char* n, uint32_t k, const char* f) {
        auto& p = kids[i];
        p = std::make_unique<Node>();
        p->id = i; p->name = n; p->kind = k; p->fmt = f;
        return *p;
    }
    Node* find_name(const std::string& n) {
        for (auto& kv : kids) if (kv.second->name == n) return kv.second.get();
        return nullptr;
    }
};

std::mutex g_mu;   // guards the values of writable oids

void pack(Out& o, const void* p, size_t n) { o.insert(o.end(), (const uint8_t*)p, (const uint8_t*)p + n); }
void pack_i32(Out& o, int32_t v) { pack(o, &v, 4); }
void pack_i64(Out& o, int64_t v) { pack(o, &v, 8); }
void pack_str(Out& o, const std::string& s) { pack(o, s.c_str(), s.size() + 1); }

Node& nd(Node& p, int id, const char* name, uint32_t fl = F_RD | F_LOCKED) { return p.add(id, name, T_NODE | fl, "N"); }

Node& lint(Node& p, int id, const char* name, std::function<int64_t()> f, uint32_t fl = F_RD | F_LOCKED, const char* fmt = "I") {
    Node& n = p.add(id, name, T_INT | fl, fmt);
    n.get = [f](Ctx&, Out& o) { pack_i32(o, (int32_t)f()); return 0; };
    return n;
}
Node& lquad(Node& p, int id, const char* name, std::function<int64_t()> f, bool dual = false, uint32_t fl = F_RD | F_LOCKED) {
    Node& n = p.add(id, name, T_QUAD | fl, "Q");
    n.dual = dual;
    n.get = [f](Ctx&, Out& o) { pack_i64(o, f()); return 0; };
    return n;
}
Node& lstr(Node& p, int id, const char* name, std::function<std::string()> f, uint32_t fl = F_RD | F_LOCKED) {
    Node& n = p.add(id, name, T_STR | fl, "A");
    n.get = [f](Ctx&, Out& o) { pack_str(o, f()); return 0; };
    return n;
}
Node& lstruct(Node& p, int id, const char* name, const char* fmt, std::function<Out()> f, uint32_t fl = F_RD | F_LOCKED) {
    Node& n = p.add(id, name, T_OPAQ | fl, fmt);
    n.get = [f](Ctx&, Out& o) { o = f(); return 0; };
    return n;
}
Node& rwint(Node& p, int id, const char* name, int64_t init, std::function<int(int64_t old, int64_t nv)> check = nullptr) {
    auto v = std::make_shared<int64_t>(init);
    Node& n = p.add(id, name, T_INT | F_RD | F_WR | F_LOCKED, "I");
    n.get = [v](Ctx&, Out& o) { std::lock_guard<std::mutex> g(g_mu); pack_i32(o, (int32_t)*v); return 0; };
    n.set = [v, check](Ctx&, const uint8_t* d, size_t len) {
        if (len != 4) return EINVAL;
        int32_t x; memcpy(&x, d, 4);
        std::lock_guard<std::mutex> g(g_mu);
        if (check) { int e = check(*v, x); if (e) return e; }
        *v = x;
        return 0;
    };
    return n;
}
Node& rwstr(Node& p, int id, const char* name, const std::string& init, size_t maxlen = 255) {
    auto v = std::make_shared<std::string>(init);
    Node& n = p.add(id, name, T_STR | F_RD | F_WR | F_LOCKED, "A");
    n.get = [v](Ctx&, Out& o) { std::lock_guard<std::mutex> g(g_mu); pack_str(o, *v); return 0; };
    n.set = [v, maxlen](Ctx&, const uint8_t* d, size_t len) {
        std::string s((const char*)d, len);
        while (!s.empty() && s.back() == 0) s.pop_back();
        if (s.size() > maxlen) return EINVAL;
        std::lock_guard<std::mutex> g(g_mu);
        *v = s;
        return 0;
    };
    return n;
}

timeval boot_time() {
    static const timeval t = [] { timeval x; gettimeofday(&x, nullptr); return x; }();   // emulator start
    return t;
}

std::string fmt_uuid(uint64_t a, uint64_t b) {
    char s[40];
    snprintf(s, sizeof s, "%08X-%04X-4%03X-%04X-%012llX", (unsigned)(a >> 32), (unsigned)((a >> 16) & 0xffff), (unsigned)(a & 0xfff),
             (unsigned)(0x8000 | ((b >> 48) & 0x3fff)), (unsigned long long)(b & 0xffffffffffffull));
    return s;
}
uint64_t fnv(const std::string& s, uint64_t h = 1469598103934665603ull) {
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
    return h;
}

// --- profile-derived values ---
int64_t cpu_hz() {
    if (profile::dev().cpu_hz) return profile::dev().cpu_hz;
    std::string m = profile::dev().hw_machine;
    if (m == "iPhone2,1" || m == "iPhone2,2") return 600000000;   // 3GS (S5L8920)
    if (m.compare(0, 8, "iPhone1,") == 0) return 412000000;
    return 800000000;                                             // A4 (iPhone 4)
}
int64_t phys_bytes() { return (int64_t)profile::physmem_mb() << 20; }
int64_t user_bytes() { return (int64_t)(profile::physmem_mb() * 25 / 32) << 20; }   // 400 of 512 MB, as before

std::string os_str(const char* what) {
    const auto& os = profile::os();
    const auto& d = profile::dev();
    std::string n = what;
    if (n == "osrelease") return os.osrelease;
    if (n == "osversion") return os.build;
    if (n == "version")
        return std::string("Darwin Kernel Version ") + os.osrelease + ": ios-user (usermode); root:" + os.xnu + "/" + d.kernel_config;
    return "";
}

// kern.procargs / kern.procargs2 (xnu sysctl_procargsx): [argc] exec_path NUL(s) argv strings env strings.
int procargs(Ctx& c, Out& o, bool with_argc) {
    if (c.nrest < 1) return EINVAL;
    int pid = c.rest[0];
    if (pid <= 0) return EINVAL;
    ProcArgs pa;
    {
        std::lock_guard<std::mutex> g(c.k.ipc.mu);
        Task* t = c.k.find_task(pid);
        if (!t || t->reaped) return ESRCH;
        if (t->zombie) return EINVAL;
        bool found = false;
        Task* cur = t;
        for (int depth = 0; cur && depth < 8 && !found; depth++) {   // a forked child shares its parent's image until it execs
            std::lock_guard<std::mutex> g2(g_args_mu);
            auto it = g_args.find(cur->mem);
            if (it != g_args.end()) { pa = it->second; found = true; break; }
            cur = cur->ppid > 0 ? c.k.find_task(cur->ppid) : nullptr;
        }
        if (!found) { pa.path = t->exe; pa.argv = {t->exe}; }
    }
    if (with_argc) pack_i32(o, (int32_t)pa.argv.size());
    pack_str(o, pa.path);
    while (o.size() & 3) o.push_back(0);   // xnu pads the path with NULs
    for (auto& s : pa.argv) pack_str(o, s);
    for (auto& s : pa.envp) pack_str(o, s);
    return 0;
}

Node& build_tree() {
    static Node root;
    static bool done = false;
    if (done) return root;
    done = true;

    // CTL_UNSPEC: sysctl.* introspection (dispatched before the tree; listed so name2oid("sysctl.name2oid") works)
    Node& sy = nd(root, 0, "sysctl");
    lstr(sy, 1, "debug", [] { return std::string(); }, F_RD | F_MASKED);
    lstr(sy, 2, "next", [] { return std::string(); }, F_RD | F_MASKED);
    lstr(sy, 3, "name2oid", [] { return std::string(); }, F_RD | F_WR | F_ANY | F_MASKED);
    lstr(sy, 4, "oidfmt", [] { return std::string(); }, F_RD | F_MASKED);
    lstr(sy, 5, "name", [] { return std::string(); }, F_RD | F_MASKED);

    // ---- kern (1) ----
    Node& kn = nd(root, 1, "kern");
    lstr(kn, 1, "ostype", [] { return std::string("Darwin"); });
    lstr(kn, 2, "osrelease", [] { return os_str("osrelease"); });
    lint(kn, 3, "osrevision", [] { return (int64_t)profile::os().osrevision; });
    lstr(kn, 4, "version", [] { return os_str("version"); });
    rwint(kn, 5, "maxvnodes", std::max<int64_t>(4096, (int64_t)profile::physmem_mb() * 8));
    rwint(kn, 6, "maxproc", 532);
    rwint(kn, 7, "maxfiles", 12288);
    lint(kn, 8, "argmax", [] { return (int64_t)262144; });
    rwint(kn, 9, "securelevel", 0, [](int64_t old, int64_t nv) { return nv < old ? EPERM : 0; });   // can only be raised
    rwstr(kn, 10, "hostname", "iPhone", 255);
    rwint(kn, 11, "hostid", 0);
    lstruct(kn, 12, "clockrate", "S,clockinfo", [] {   // struct clockinfo {hz, tick, tickadj, stathz, profhz}
        int32_t ci[5] = {100, 10000, 0, 100, 100};
        Out o; pack(o, ci, sizeof ci); return o;
    });
    {
        Node& pr = nd(kn, 14, "proc");   // served by kern_proc_sysctl (kern/proc.cpp) before the tree; listed for names
        const char* names[] = {"all", "pid", "pgrp", "session", "tty", "uid", "ruid", "lcid"};
        for (int i = 0; i < 8; i++) {
            Node& n = pr.add(i, names[i], T_NODE | F_RD | F_LOCKED, "N");
            n.takes_rest = true;
            n.get = [](Ctx&, Out&) { return ENOENT; };
        }
    }
    lint(kn, 17, "posix1version", [] { return (int64_t)200112; });
    lint(kn, 18, "ngroups", [] { return (int64_t)16; });
    lint(kn, 19, "job_control", [] { return (int64_t)1; });
    lint(kn, 20, "saved_ids", [] { return (int64_t)1; });
    lstruct(kn, 21, "boottime", "S,timeval", [] {   // armv7 struct timeval {long tv_sec; int tv_usec}
        timeval t = boot_time();
        int32_t b[2] = {(int32_t)t.tv_sec, (int32_t)t.tv_usec};
        Out o; pack(o, b, 8); return o;
    });
    rwstr(kn, 22, "nisdomainname", "", 255);   // KERN_NISDOMAINNAME is 22 in the iOS 6 sys/sysctl.h (was registered at 24)
    {
        Node& kd = nd(kn, 24, "kdebug");   // KERN_KDEBUG: no kernel tracing; KERN_KDGETBUF (5) reports an empty buffer
        for (int i = 1; i <= 22; i++) {
            if (i == 13) continue;
            static char nm[24][12];
            snprintf(nm[i], sizeof nm[i], "op%d", i);
            Node& n = kd.add(i, nm[i], T_OPAQ | F_RD | F_WR | F_LOCKED, "S");
            n.get = [i](Ctx&, Out& o) {
                if (i != 5) return EINVAL;
                int32_t kbufinfo[5] = {};   // nkdbufs, nolog, flags, nkdthreads, bufid
                pack(o, kbufinfo, sizeof kbufinfo);
                return 0;
            };
            n.set = [](Ctx&, const uint8_t*, size_t) { return EINVAL; };
        }
        kd.get = nullptr;
    }
    lint(kn, 29, "maxfilesperproc", [] { return (int64_t)10240; });
    rwint(kn, 30, "maxprocperuid", 266);
    {
        Node& ipc = nd(kn, 32, "ipc");
        rwint(ipc, 1, "maxsockbuf", 8388608);
        lint(ipc, 2, "sockbuf_waste_factor", [] { return (int64_t)8; });
        rwint(ipc, 3, "somaxconn", 128);
        lint(ipc, 9, "nmbclusters", [] { return (int64_t)4096; });
        lint(ipc, 10, "soqlimitcompat", [] { return (int64_t)1; });
    }
    lint(kn, 35, "usrstack", [] { return (int64_t)profile::os().usrstack; });   // KERN_USRSTACK32
{   // KERN_USRSTACK64 (quad): the caller's stack top. arm64 libSystem asks for it.
    Node& n = kn.add(59, "usrstack64", T_QUAD | F_RD | F_LOCKED, "Q");
    n.get = [](Ctx& c, Out& o) {
        pack_i64(o, c.k.mem().is64 ? (int64_t)abi64::va(abi64::kUsrStack) : (int64_t)profile::os().usrstack);
        return 0;
    };
}
    lint(kn, 40, "netboot", [] { return (int64_t)0; });             // launchctl: not a netboot
    {
        // iOS 13 libsystem_darwin: all status bits = 0b10 = customer.
        // For containermanagerd, return 0 so _os_variant_uses_ephemeral_storage queries hw.ephemeral_storage (=1)
        // and skips SEP enterprise persona resync.
        Node& n = kn.add(0x150, "osvariant_status", T_QUAD | F_RD | F_LOCKED, "Q");
        n.get = [](Ctx& c, Out& o) {
            const auto& exe = c.k.task().exe;
            const bool is_cm = exe.size() >= 18 && exe.compare(exe.size() - 18, 18, "/containermanagerd") == 0;
            // Bit 14..15 = 0b11 (VP_EPHEMERAL_STORAGE = true) for containermanagerd so it skips SEP persona resync.
            pack_i64(o, (int64_t)(is_cm ? 0x700100002aaaeaaaull : 0x700100002aaaaaaaull));
            return 0;
        };
    }
    {
        Node& n = kn.add(38, "procargs", T_OPAQ | F_RD | F_ANY | F_LOCKED, "S");
        n.takes_rest = true;
        n.get = [](Ctx& c, Out& o) { return procargs(c, o, false); };
    }
    {
        Node& n = kn.add(49, "procargs2", T_OPAQ | F_RD | F_ANY | F_LOCKED, "S");
        n.takes_rest = true;
        n.get = [](Ctx& c, Out& o) { return procargs(c, o, true); };
    }
    rwstr(kn, 50, "corefile", "/cores/core.%P", 1023);
    rwint(kn, 51, "coredump", 0);
    rwint(kn, 52, "sugid_coredump", 0);
    {
        // KERN_SHREG_PRIVATIZABLE (xnu-933): 1 makes iPhone OS 1.x dyld map split-seg dylibs at their preferred
        // shared-region address with shared_region_map_file_np (299); 0 sends every one through its private
        // "outside" path, which walks sNextAltLoadAddress across the whole VA and runs out (WebKit). Only iOS 1.
        Node& n = kn.add(54, "shreg_private", T_INT | F_RD | F_LOCKED, "I");
        n.get = [](Ctx&, Out& o) {
            if (profile::os().version[0] != '1') return ENOENT;
            pack_i32(o, 1);
            return 0;
        };
    }
    rwint(kn, 64, "speculative_reads_disabled", 0);
    lstr(kn, 65, "osversion", [] { return os_str("osversion"); });
    lint(kn, 66, "safeboot", [] { return (int64_t)0; });
    {
        Node& tty = nd(kn, 69, "tty");
        lint(tty, 1, "ptmx_max", [] { return (int64_t)127; });
    }
    lstr(kn, 200, "bootargs", [] { return std::string(); });   // ours (not an xnu number)
    // OID_AUTO kern oids (xnu numbers them at boot; ours)
    lstr(kn, 0x101, "uuid", [] {
        const auto& os = profile::os();
        std::string s = std::string(os.build) + os.osrelease;
        return fmt_uuid(fnv(s), fnv(s, 7));
    });
    lstr(kn, 0x102, "bootsessionuuid", [] {
        timeval t = boot_time();
        return fmt_uuid((uint64_t)t.tv_sec * 1000003u + t.tv_usec, fnv("bootsession", (uint64_t)t.tv_sec));
    });
    lint(kn, 0x103, "memorystatus_level", [] { return (int64_t)70; });   // percent of memory free
    // kern.monotonicclock_usecs (xnu-2782, "Q"): monotonic clock in microseconds, counting sleep. PowerlogCore's
    // time manager reads it; without it aggregated threw on a nil reference time every few seconds (respawn loop).
    if (profile::ios8plus()) {
        lquad(kn, 0x104, "monotonicclock_usecs", [] {
            uint64_t v[2] = {};
            size_t l = sizeof v;
            if (sysctlbyname("kern.monotonicclock_usecs", v, &l, nullptr, 0) == 0 && v[0]) return (int64_t)v[0];
            timespec ts; clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
            return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
        });
        lquad(kn, 0x105, "monotonicclock_rate_usecs", [] { return (int64_t)30; });   // tick of that clock (host value)
    }

    // ---- vm (2) ----
    Node& vm = nd(root, 2, "vm");
    lstruct(vm, 2, "loadavg", "S,loadavg", [] {   // struct loadavg {fixpt_t ldavg[3]; long fscale}
        uint32_t la[4] = {100, 100, 100, 1000};
        Out o; pack(o, la, sizeof la); return o;
    });
    lstruct(vm, 5, "swapusage", "S,xsw_usage", [] {   // struct xsw_usage {u64 total, avail, used; u32 pagesize; int encrypted}: no swap
        uint8_t b[32] = {};
        uint32_t ps = 4096; memcpy(b + 24, &ps, 4);
        Out o; pack(o, b, sizeof b); return o;
    });
    lint(vm, 300, "shared_region_version", [] { return (int64_t)3; });   // xnu-1357; iOS 3 dyld asks (ours); iOS 4+ dyld never does
    { Node& n = lint(vm, 0x101, "pagesize", [] { return (int64_t)4096; });
      n.get = [](Ctx& c, Out& o) { pack_i32(o, c.k.mem().is64 ? 16384 : 4096); return 0; }; }
    lint(vm, 0x102, "page_free_count", [] { return (int64_t)(profile::physmem_mb() * 256 / 10); });   // ~10% of pages
    lint(vm, 0x103, "page_speculative_count", [] { return (int64_t)0; });
    lint(vm, 0x104, "page_purgeable_count", [] { return (int64_t)0; });
    lint(vm, 0x105, "page_free_wanted", [] { return (int64_t)0; });
    lint(vm, 0x106, "page_reusable_count", [] { return (int64_t)0; });
    lint(vm, 0x107, "memory_pressure", [] { return (int64_t)0; });

    // ---- net (4) ----
    Node& net = nd(root, 4, "net");
    {
        Node& lo = nd(net, 1, "local");   // PF_LOCAL
        Node& st = nd(lo, 1, "stream");
        lint(st, 1, "sendspace", [] { return (int64_t)32768; });
        lint(st, 2, "recvspace", [] { return (int64_t)32768; });
        Node& dg = nd(lo, 2, "dgram");
        lint(dg, 1, "maxdgram", [] { return (int64_t)2048; });
        lint(dg, 2, "recvspace", [] { return (int64_t)4096; });
    }
    {
        Node& inet = nd(net, 2, "inet");   // PF_INET
        Node& ip = nd(inet, 0, "ip");      // IPPROTO_IP
        rwint(ip, 1, "forwarding", 0);
        rwint(ip, 2, "redirect", 1);
        rwint(ip, 3, "ttl", 64);
        rwint(ip, 5, "rtexpire", 3600);
        rwint(ip, 6, "rtminexpire", 10);
        rwint(ip, 7, "rtmaxcache", 128);
        rwint(ip, 8, "sourceroute", 0);
        rwint(ip, 9, "directed-broadcast", 0);
        lint(ip, 10, "intr_queue_maxlen", [] { return (int64_t)256; });
        rwint(ip, 13, "accept_sourceroute", 0);
        rwint(ip, 14, "fastforwarding", 0);
        Node& tcp = nd(inet, 6, "tcp");    // IPPROTO_TCP
        rwint(tcp, 1, "do_rfc1323", 1);
        rwint(tcp, 2, "do_rfc1644", 0);
        rwint(tcp, 3, "mssdflt", 512);
        rwint(tcp, 5, "rttdflt", 3);
        rwint(tcp, 6, "keepidle", 7200000);
        rwint(tcp, 7, "keepintvl", 75000);
        rwint(tcp, 8, "sendspace", 131072);
        rwint(tcp, 9, "recvspace", 131072);
        rwint(tcp, 10, "keepinit", 75000);
        rwint(tcp, 13, "v6mssdflt", 1024);
        rwint(tcp, 0x101, "delayed_ack", 3);
        rwint(tcp, 0x102, "blackhole", 0);
        Node& udp = nd(inet, 17, "udp");   // IPPROTO_UDP
        rwint(udp, 1, "checksum", 1);
        rwint(udp, 3, "maxdgram", 9216);
        rwint(udp, 4, "recvspace", 42080);
        rwint(udp, 0x101, "blackhole", 0);
    }
    {
        Node& rt = nd(net, 17, "route");   // PF_ROUTE: NET_RT_* is served by net::route_sysctl before the tree
        rt.takes_rest = true;
        rt.get = [](Ctx&, Out&) { return ENOENT; };
    }

    // ---- debug (5): empty ----
    nd(root, 5, "debug");

    // ---- hw (6) ----
    Node& hw = nd(root, 6, "hw");
    lstr(hw, 1, "machine", [] { return std::string(profile::dev().hw_machine); });
    lstr(hw, 2, "model", [] { return std::string(profile::dev().hw_model); });
    {
        // iOS 13 containermanagerd: without SEP/persona.kb, skip enterprise persona resync (60s retry + abort)
        // and use standard single-user mobile containers.
        Node& n = hw.add(0x160, "ephemeral_storage", T_INT | F_RD | F_LOCKED, "I");
        n.get = [](Ctx& c, Out& o) {
            const auto& exe = c.k.task().exe;
            const bool is_cm = exe.size() >= 18 && exe.compare(exe.size() - 18, 18, "/containermanagerd") == 0;
            pack_i32(o, is_cm ? 1 : 0);
            return 0;
        };
    }
    lint(hw, 3, "ncpu", [] { return (int64_t)profile::ncpu(); });
    lint(hw, 4, "byteorder", [] { return (int64_t)1234; });
    lint(hw, 5, "physmem", phys_bytes, F_RD | F_LOCKED | F_MASKED, "IU");
    lint(hw, 6, "usermem", user_bytes, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 7, "pagesize_compat", [] { return (int64_t)4096; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 13, "vectorunit", [] { return (int64_t)1; }, F_RD | F_LOCKED | F_MASKED);                  // NEON
    lint(hw, 14, "busfrequency_compat", [] { return (int64_t)100000000; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 15, "cpufrequency_compat", cpu_hz, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 16, "cachelinesize_compat", [] { return (int64_t)64; }, F_RD | F_LOCKED | F_MASKED);       // Cortex-A8
    lint(hw, 17, "l1icachesize_compat", [] { return (int64_t)32768; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 18, "l1dcachesize_compat", [] { return (int64_t)32768; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 19, "l2settings", [] { return (int64_t)0; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 20, "l2cachesize_compat", [] { return (int64_t)profile::dev().l2_cache; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 21, "l3settings", [] { return (int64_t)0; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 22, "l3cachesize_compat", [] { return (int64_t)0; }, F_RD | F_LOCKED | F_MASKED);
    lint(hw, 23, "tbfrequency_compat", [] { return (int64_t)24000000; }, F_RD | F_LOCKED | F_MASKED);
    lquad(hw, 24, "memsize", phys_bytes);
    lint(hw, 25, "availcpu", [] { return (int64_t)profile::ncpu(); });
    lint(hw, 100, "cputype", [] { return profile::dev().arm64 ? (int64_t)0x0100000c : (int64_t)12; });
    lint(hw, 101, "cpusubtype", [] { return (int64_t)profile::dev().cpu_subtype; });
    lint(hw, 102, "cpufamily", [] { return (int64_t)profile::dev().cpu_family; }, F_RD | F_LOCKED, "IU");   // A4: CPUFAMILY_ARM_13 (Cortex-A8)
    lquad(hw, 103, "cachelinesize", [] { return (int64_t)64; }, true);
    lint(hw, 104, "logicalcpu", [] { return (int64_t)profile::ncpu(); });
    lint(hw, 105, "physicalcpu", [] { return (int64_t)profile::ncpu(); });
    lint(hw, 106, "logicalcpu_max", [] { return (int64_t)profile::ncpu(); });
    lint(hw, 107, "physicalcpu_max", [] { return (int64_t)profile::ncpu(); });
    lint(hw, 108, "activecpu", [] { return (int64_t)profile::ncpu(); });
    { Node& n = lquad(hw, 109, "pagesize", [] { return (int64_t)4096; }, true);
      n.get = [](Ctx& c, Out& o) { pack_i64(o, c.k.mem().is64 ? 16384 : 4096); return 0; }; }
    lquad(hw, 110, "busfrequency", [] { return (int64_t)100000000; });
    lquad(hw, 111, "busfrequency_min", [] { return (int64_t)100000000; });
    lquad(hw, 112, "busfrequency_max", [] { return (int64_t)100000000; });
    lquad(hw, 113, "cpufrequency", cpu_hz);
    lquad(hw, 114, "cpufrequency_min", cpu_hz);
    lquad(hw, 115, "cpufrequency_max", cpu_hz);
    lquad(hw, 116, "l1icachesize", [] { return (int64_t)32768; }, true);
    lquad(hw, 117, "l1dcachesize", [] { return (int64_t)32768; }, true);
    lquad(hw, 118, "l2cachesize", [] { return (int64_t)profile::dev().l2_cache; }, true);
    lquad(hw, 119, "l3cachesize", [] { return (int64_t)0; }, true);
    lquad(hw, 120, "tbfrequency", [] { return (int64_t)24000000; });
    lint(hw, 121, "packages", [] { return (int64_t)1; });
    lint(hw, 122, "cputhreadtype", [] { return (int64_t)0; });
    lint(hw, 123, "cpu64bit_capable", [] { return profile::dev().arm64 ? (int64_t)1 : (int64_t)0; });
    lstr(hw, 124, "targettype", [] {   // N90AP -> N90
        std::string m = profile::dev().hw_model;
        if (m.size() > 2 && m.compare(m.size() - 2, 2, "AP") == 0) m.resize(m.size() - 2);
        return m;
    });
    {
        Node& op = nd(hw, 125, "optional", F_RD | F_WR | F_LOCKED);
        lint(op, 1, "floatingpoint", [] { return (int64_t)1; });
        lint(op, 2, "neon", [] { return (int64_t)1; });
        lint(op, 3, "arm64", [] { return profile::dev().arm64 ? (int64_t)1 : (int64_t)0; });
        lint(op, 4, "neon_hpfp", [] { return (int64_t)1; });
        lint(op, 5, "neon_fp16", [] { return profile::dev().arm64 ? (int64_t)1 : (int64_t)0; });
    }

    // ---- machdep (7): nothing on ARM in iOS 6 ----
    nd(root, 7, "machdep");
    return root;
}

std::mutex g_log_mu;
std::set<std::string> g_logged;
void log_unknown(const std::string& key, const char* fmt, const std::string& detail, int namelen) {
    std::lock_guard<std::mutex> g(g_log_mu);
    if (!g_logged.insert(key).second) return;
    if (namelen >= 0) fprintf(stderr, fmt, detail.c_str(), (unsigned)namelen);
    else fprintf(stderr, fmt, detail.c_str());
}

// Copies out like put_out used to (ENOMEM tells the caller the needed length), but a short buffer still receives the head.
Ret emit(Kernel& k, uint32_t oldp, uint32_t oldlenp, const uint8_t* data, size_t len) {
    if (!oldlenp) return Ret::ok(0);
    uint32_t cap = abi64::rd_size(k.mem(), oldlenp);
    if (oldp) {
        if (cap < len) {
            if (cap) k.mem().write(oldp, data, cap);
            abi64::wr_size(k.mem(), oldlenp, (uint32_t)len);
            return Ret::fail(ENOMEM);
        }
        k.mem().write(oldp, data, (uint32_t)len);
    }
    abi64::wr_size(k.mem(), oldlenp, (uint32_t)len);
    return Ret::ok(0);
}

void walk_leaves(Node& n, std::vector<int>& path, std::vector<std::vector<int>>& out) {
    for (auto& kv : n.kids) {
        Node& c = *kv.second;
        path.push_back(c.id);
        if (c.get || c.takes_rest) {
            if (!(c.kind & F_MASKED)) out.push_back(path);
        } else {
            walk_leaves(c, path, out);
        }
        path.pop_back();
    }
}

Node* node_for(Node& root, const int* mib, int n) {
    Node* cur = &root;
    for (int i = 0; i < n; i++) {
        auto it = cur->kids.find(mib[i]);
        if (it == cur->kids.end()) return nullptr;
        cur = it->second.get();
    }
    return cur;
}

std::string mib_str(const int* mib, uint32_t n) {
    std::string s = "{";
    for (uint32_t i = 0; i < n && i < 4; i++) s += (i ? "," : "") + std::to_string(mib[i]);
    for (uint32_t i = n; i < 4; i++) s += ",0";
    return s + "}";
}

}  // namespace

// a = sysctl args: name, namelen, oldp, oldlenp, newp, newlen.
Ret sysctl_dispatch_mib(Kernel& k, const int* mib, uint32_t namelen, const uint32_t* a);
// Name -> oid (name2oid, sysctlbyname). False if a component is unknown.
bool sysctl_name2oid(const std::string& name, std::vector<int>& ids) {
    Node* cur = &build_tree();
    size_t pos = 0;
    if (name.empty()) return false;
    while (pos <= name.size()) {
        size_t dot = name.find('.', pos);
        std::string part = name.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
        Node* c = part.empty() ? nullptr : cur->find_name(part);
        if (!c) return false;
        ids.push_back(c->id);
        cur = c;
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return ids.size() <= 12;
}

Ret sysctl_dispatch(Kernel& k, const uint32_t* a) {
    uint32_t namelen = a[1];
    if (namelen < 1 || namelen > 12) return Ret::fail(EINVAL);
    int mib[12] = {};
    for (uint32_t i = 0; i < namelen; i++) mib[i] = (int)k.mem().r32(a[0] + 4 * i);
    return sysctl_dispatch_mib(k, mib, namelen, a);
}

// a[2..5] = oldp, oldlenp, newp, newlen (a[0], a[1] unused: the oid is mib[0..namelen)).
Ret sysctl_dispatch_mib(Kernel& k, const int* mib, uint32_t namelen, const uint32_t* a) {
    Node& root = build_tree();
    if (namelen < 1 || namelen > 12) return Ret::fail(EINVAL);
    const uint32_t oldp = a[2], oldlenp = a[3], newp = a[4], newlen = a[5];

    if (mib[0] == 0 && namelen >= 2) {   // CTL_UNSPEC introspection
        auto out_ints = [&](const std::vector<int>& v) { return emit(k, oldp, oldlenp, (const uint8_t*)v.data(), v.size() * 4); };
        switch (mib[1]) {
        case 1:   // sysctl.debug: no debug variables
            return emit(k, oldp, oldlenp, (const uint8_t*)"", 1);
        case 2: {   // next: the leaf oid after mib[2..]
            std::vector<std::vector<int>> all;
            std::vector<int> path;
            walk_leaves(root, path, all);
            std::vector<int> in(mib + 2, mib + namelen);
            for (auto& l : all)
                if (std::lexicographical_compare(in.begin(), in.end(), l.begin(), l.end())) return out_ints(l);
            return Ret::fail(ENOENT);
        }
        case 3: {   // name2oid (sysctlbyname)
            if (!newp || !newlen) return Ret::fail(ENOENT);
            std::string name = k.mem().read_str(newp, std::min<uint32_t>(newlen, 1024));
            while (!name.empty() && name.back() == 0) name.pop_back();
            std::vector<int> ids;
            if (!sysctl_name2oid(name, ids)) {
                log_unknown("name:" + name, "[sysctl] UNKNOWN name \"%s\" -> ENOENT\n", name, -1);
                return Ret::fail(ENOENT);
            }
            return out_ints(ids);
        }
        case 4: {   // oidfmt: u32 kind, format string
            Node* n = node_for(root, mib + 2, (int)namelen - 2);
            if (!n || namelen < 3) return Ret::fail(ENOENT);
            Out o;
            pack_i32(o, (int32_t)n->kind);
            pack_str(o, n->fmt);
            return emit(k, oldp, oldlenp, o.data(), o.size());
        }
        case 5: {   // oid -> name
            Node* cur = &root;
            std::string name;
            for (uint32_t i = 2; i < namelen; i++) {
                auto it = cur->kids.find(mib[i]);
                if (it == cur->kids.end()) return Ret::fail(ENOENT);
                cur = it->second.get();
                if (i > 2) name += '.';
                name += cur->name;
            }
            if (namelen < 3) return Ret::fail(ENOENT);
            return emit(k, oldp, oldlenp, (const uint8_t*)name.c_str(), name.size() + 1);
        }
        default: break;
        }
    }

    // Walk the tree. A takes_rest node stops the walk and receives the remaining components.
    Node* cur = &root;
    uint32_t i = 0;
    for (; i < namelen; i++) {
        auto it = cur->kids.find(mib[i]);
        if (it == cur->kids.end()) break;
        cur = it->second.get();
        if (cur->takes_rest) { i++; break; }
    }
    bool found = cur != &root && ((i == namelen) || cur->takes_rest) && (cur->get || cur->takes_rest);
    if (!found) {
        if (cur != &root && i == namelen && !cur->get) return Ret::fail(ENOENT);   // a plain node: nothing to read
        log_unknown(mib_str(mib, namelen) + std::to_string(namelen), "[sysctl] UNKNOWN mib %s len %u -> ENOENT\n", mib_str(mib, namelen), namelen);
        return Ret::fail(ENOENT);
    }
    if (k.trace) fprintf(stderr, "[sysctl] %d %s: %s%s\n", k.task().pid, k.task().exe.c_str(), cur->name.c_str(), newp ? " (set)" : "");
    if (newp && (!(cur->kind & F_WR) || !cur->set)) return Ret::fail(EPERM);

    // Activation shim: lockdownd's dealwith_activation short-circuits to "Activated" on dev
    // boards (hw.model ending in "DEV", not K48). Activation records need Apple's signature,
    // so lockdownd alone sees the profile's dev_model (N90DEV); it reads hw.model nowhere else. IOSUSER_NO_HACTIVATE=1: off.
    // iOS 8 moved dealwith_activation into mobactivationd, which reads hw.model itself: same shim for it.
    static const bool hact = !getenv("IOSUSER_NO_HACTIVATE");
    if (hact && namelen == 2 && mib[0] == 6 && mib[1] == 2 && !newp &&
        (k.task().exe == "/usr/libexec/lockdownd" ||
         k.task().exe == "/usr/libexec/mobileactivationd" ||
         k.task().exe == "/System/Library/PrivateFrameworks/MobileActivation.framework/Support/mobactivationd")) {
        const char* dm = profile::dev().dev_model;
        return emit(k, oldp, oldlenp, (const uint8_t*)dm, strlen(dm) + 1);
    }

    Ctx c{k, mib + i, (int)(namelen - i)};
    Out o;
    int e = cur->get ? cur->get(c, o) : ENOENT;
    if (e) return Ret::fail(e);
    if (cur->dual && o.size() == 8 && oldp && oldlenp && abi64::rd_size(k.mem(), oldlenp) == 4) o.resize(4);   // int-sized caller
    Ret r = (oldp || oldlenp) ? emit(k, oldp, oldlenp, o.data(), o.size()) : Ret::ok(0);
    if (r.err) return r;
    if (newp) {
        std::string nv = newlen ? k.mem().read_str(newp, newlen) : std::string();
        int se = cur->set(c, (const uint8_t*)nv.data(), nv.size());
        if (se) return Ret::fail(se);
    }
    return Ret::ok(0);
}

}  // namespace kern
