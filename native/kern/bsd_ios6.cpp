// iOS 6 (xnu-2107) BSD syscalls that iOS 4 does not have, and the numbers that moved.
// Registered only by ios6_table() (kern/syscalls_ios6.cpp).
#include "kern/kernel.h"
#include "profile/profile.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace kern {
namespace {

using namespace ipc;

BsdFn g_open = nullptr, g_close = nullptr, g_csops = nullptr;

Ret sys_ok(Kernel&, const uint32_t*) { return Ret::ok(0); }
Ret sys_einval(Kernel&, const uint32_t*) { return Ret::fail(22); }

// settid(uid, gid) / gettid(uid*, gid*): per-thread override identity (xnu-2050 kern_prot.c), used by
// pthread_setugid_np (fseventsd serves each client as that client's uid). Only recorded: file access
// is not checked against credentials here. KAUTH_UID_NONE (-101) reverts; assuming twice or reverting
// without an identity is EPERM. gettid without one is ESRCH.
Ret sys_settid(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    if (a[0] == 0xffffff9bu) {
        if (!th.assumed_id) return Ret::fail(EPERM);
        th.assumed_id = false;
        return Ret::ok(0);
    }
    if (th.assumed_id) return Ret::fail(EPERM);
    th.assumed_id = true; th.tid_uid = a[0]; th.tid_gid = a[1];
    return Ret::ok(0);
}
Ret sys_gettid(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    if (!th.assumed_id) return Ret::fail(ESRCH);
    if (!k.mem().write(a[0], &th.tid_uid, 4) || !k.mem().write(a[1], &th.tid_gid, 4)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

// ledger(cmd, arg1, arg2, arg3) (xnu-2050 sys_generic.c, osfmk/kern/ledger.c): the per-task ledger. Every task has
// one, built from the kernel's task template (task.c init_task_ledgers): 2050/2107 for iOS 6, 2423 for iOS 7, which
// adds iokit_mem, phys_footprint, phys_compressed and the purgeable entries (DuetLST looks up phys_footprint).
// Callers size their buffers from LEDGER_INFO's li_entries and the counts written back, so those must be filled.
// Balances: no accounting here, so the physmem entries report the same resident estimate as task_info; the rest 0.
// LEDGER_LIMIT is LEDGER_DEBUG-only in XNU, so EINVAL like any other cmd.
struct LedgerEntry { const char *name, *group, *units; bool rss; };
const LedgerEntry kLedger6[] = {
    {"cpu_time", "sched", "ns", false},          {"tkm_private", "physmem", "bytes", false},
    {"tkm_shared", "physmem", "bytes", false},   {"phys_mem", "physmem", "bytes", true},
    {"wired_mem", "physmem", "bytes", false},    {"platform_idle_wakeups", "power", "count", false},
    {"interrupt_wakeups", "power", "count", false},
};
const LedgerEntry kLedger7[] = {
    {"cpu_time", "sched", "ns", false},          {"tkm_private", "physmem", "bytes", false},
    {"tkm_shared", "physmem", "bytes", false},   {"phys_mem", "physmem", "bytes", true},
    {"wired_mem", "physmem", "bytes", false},    {"iokit_mem", "physmem", "bytes", false},
    {"phys_footprint", "physmem", "bytes", true}, {"phys_compressed", "physmem", "bytes", false},
    {"purgeable_volatile", "physmem", "bytes", false},       {"purgeable_nonvolatile", "physmem", "bytes", false},
    {"purgeable_volatile_compress", "physmem", "bytes", false}, {"purgeable_nonvolatile_compress", "physmem", "bytes", false},
    {"platform_idle_wakeups", "power", "count", false},      {"interrupt_wakeups", "power", "count", false},
};
Ret sys_ledger(Kernel& k, const uint32_t* a) {
    enum { kInfo = 0, kEntryInfo = 1, kTemplateInfo = 2 };
    const bool ios7 = atoi(profile::os().version) >= 7;
    const LedgerEntry* tmpl = ios7 ? kLedger7 : kLedger6;
    const int n = ios7 ? (int)(sizeof kLedger7 / sizeof kLedger7[0]) : (int)(sizeof kLedger6 / sizeof kLedger6[0]);
    const uint32_t cmd = a[0];
    int32_t len = 0;
    if (cmd == kEntryInfo && !k.mem().read(a[3], &len, 4)) return Ret::fail(EFAULT);
    if (cmd == kTemplateInfo && !k.mem().read(a[2], &len, 4)) return Ret::fail(EFAULT);
    if (len < 0) return Ret::fail(EINVAL);
    if (cmd == kTemplateInfo) {
        if (len > n) len = n;
        std::vector<char> buf((size_t)len * 96, 0);
        for (int i = 0; i < len; i++) {
            strlcpy(&buf[i * 96], tmpl[i].name, 32);
            strlcpy(&buf[i * 96 + 32], tmpl[i].group, 32);
            strlcpy(&buf[i * 96 + 64], tmpl[i].units, 32);
        }
        if (len && !k.mem().write(a[1], buf.data(), buf.size())) return Ret::fail(EFAULT);
        return k.mem().write(a[2], &len, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    if (cmd != kInfo && cmd != kEntryInfo) return Ret::fail(EINVAL);
    mem::GuestMem* tm = nullptr;
    int pid = 0;
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        Task* t = k.find_task((int)a[1]);
        if (!t || t->reaped) return Ret::fail(ESRCH);
        tm = t->mem; pid = t->pid;
    }
    if (cmd == kInfo) {   // struct ledger_info: name[32], int64 id, int64 entries
        char info[48] = {};
        strlcpy(info, "Per-task ledger", 32);
        const int64_t id = pid, entries = n;
        memcpy(info + 32, &id, 8); memcpy(info + 40, &entries, 8);
        return k.mem().write(a[2], info, sizeof info) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    uint64_t vsize = 0;
    if (tm) {
        std::lock_guard<std::recursive_mutex> g(tm->mu);
        for (uint8_t p : tm->prot_table()) vsize += (p & mem::Mapped) ? mem::kPageSize : 0;
    }
    const int64_t rss = (int64_t)(vsize / 2);   // as task_info: no resident-set accounting
    std::vector<int64_t> e((size_t)n * 6, 0);   // struct ledger_entry_info: balance, credit, debit, limit, refill period, last refill
    for (int i = 0; i < n; i++) {
        if (tmpl[i].rss) e[i * 6] = e[i * 6 + 1] = rss;
        e[i * 6 + 3] = INT64_MAX;               // LEDGER_LIMIT_INFINITY
    }
    len = n;
    if (!k.mem().write(a[2], e.data(), e.size() * 8)) return Ret::fail(EFAULT);
    return k.mem().write(a[3], &len, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
}

// One fake audit session; its port is a plain port the guest can hold and pass around.
Ret audit_session_name(Kernel& k, uint32_t& name) {
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    static PortRef port;
    if (!port) port = k.ipc.new_port("audit_session");
    port->srights++;
    name = k.ipc.insert(k.task(), Right{port, PORT_SEND});
    return Ret::ok(0);
}
Ret sys_audit_session_self(Kernel& k, const uint32_t*) {
    uint32_t n = 0;
    audit_session_name(k, n);
    return Ret::ok(n);
}
Ret sys_audit_session_port(Kernel& k, const uint32_t* a) {   // (asid, *port)
    uint32_t n = 0;
    audit_session_name(k, n);
    k.mem().w32(a[1], n);
    return Ret::ok(0);
}
// getaudit_addr(auditinfo_addr*, size 0x30): auid unset, session = pid.
Ret sys_getaudit_addr(Kernel& k, const uint32_t* a) {
    uint8_t b[0x30] = {};
    uint32_t auid = 0xffffffffu, asid = (uint32_t)k.task().pid;
    memcpy(b, &auid, 4);
    memcpy(b + 36, &asid, 4);
    k.mem().write(a[0], b, a[1] < sizeof b ? a[1] : sizeof b);
    return Ret::ok(0);
}
// open_dprotected_np(path, flags, class, dpflags, mode) = open(path, flags, mode).
Ret sys_open_dprotected(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {a[0], a[1], a[4]};
    return g_open(k, b);
}
// guarded_open_np(path, guard*, guardflags, flags, mode) = open(path, flags, mode); guarded_close_np(fd, guard*).
Ret sys_guarded_open(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {a[0], a[3], a[4]};
    return g_open(k, b);
}
Ret sys_guarded_close(Kernel& k, const uint32_t* a) {
    uint32_t b[8] = {a[0]};
    return g_close(k, b);
}
// csops_audittoken(pid, ops, addr, size, audittoken*) = csops.
// csops_audittoken(pid, ops, useraddr, usersize, audittoken*): only PIDPATH (4) and ENTITLEMENTS_BLOB (7), token required.
Ret sys_csops_audittoken(Kernel& k, const uint32_t* a) {
    if (!a[4]) return Ret::fail(EINVAL);
    if (atoi(profile::os().version) < 13 && a[1] != 4 && a[1] != 7) return Ret::fail(EINVAL);
    return g_csops(k, a);
}

// fileport: a port that carries an open file description between tasks (launch_msg reply fds).
struct FilePort : ipc::KObject {
    FileRef file;
    const char* kind() const override { return "fileport"; }
    void handle(Kernel&, Task&, std::unique_ptr<Message>) override {}
};
// fileport_makeport(fd, *port)
Ret sys_fileport_makeport(Kernel& k, const uint32_t* a) {
    FileRef f = k.task().fds.get((int)a[0]);
    if (!f) return Ret::fail(9);
    auto fp = std::make_shared<FilePort>();
    fp->file = f;
    std::lock_guard<std::mutex> lk(k.ipc.mu);
    PortRef port = k.ipc.new_port("fileport", fp);
    port->srights++;
    uint32_t name = k.ipc.insert(k.task(), Right{port, PORT_SEND});
    k.mem().w32(a[1], name);
    return Ret::ok(0);
}
// fileport_makefd(port)
Ret sys_fileport_makefd(Kernel& k, const uint32_t* a) {
    FileRef f;
    {
        std::lock_guard<std::mutex> lk(k.ipc.mu);
        Entry* e = k.task().space.find(a[0]);
        if (!e || !e->port) return Ret::fail(22);
        auto* fp = dynamic_cast<FilePort*>(e->port->kobj.get());
        if (!fp) return Ret::fail(22);
        f = fp->file;
    }
    int fd = k.task().fds.install(f);
    return fd < 0 ? Ret::fail(24) : Ret::ok(fd);
}
// __mac_syscall(policy, call, arg): no Sandbox kext, nothing is enforced.
//   0 set_profile (a compiled profile: sandbox_init/sandbox_apply), 1 set_profile_builtin: accepted. sandboxd
//     applies its own profile at start and abort()s when that fails
//     (iOS 8: "Failed to enter sandbox", relaunched every 10 s).
//   2 sandbox_check(pid, op, type, ...): args {u64* result, ...}; result 0 = allowed. tccd checks
//     its clients with it; failing it made tccd deny assetsd (NSInternalInconsistencyException
//     "should be allowed to access the photo service"), which kept DataMigrator, and so
//     backboardd's bootstrap of SpringBoard, waiting.
//   5 sandbox_extension_issue_*: args {class, 0, u64 pid?, path, 0, flags, 0, char* token(2048)}:
//     write a token string (only a consume ever reads it, and that is accepted too).
//   6/7/8 extension consume/release/update: accepted.
// Others (13, ...) still fail: a 0 there would read as a verdict on an untouched result field.
Ret sys_mac_syscall_log(Kernel& k, const uint32_t* a) {
    static std::atomic<int> n{0};
    std::string pol = k.str(a[0]);
    bool ok = false;
    if (pol == "Sandbox") {
        switch (a[1]) {
        case 0: case 1: case 22: ok = true; break;
        case 2: {
            uint32_t res = k.mem().r32(a[2]);
            uint32_t z[2] = {0, 0};
            ok = res && k.mem().write(res, z, 8);
            break;
        }
        case 5: {
            uint32_t tok = k.mem().r32(a[2] + 32);
            std::string cls = k.str(k.mem().r32(a[2]));
            uint32_t pathp = k.mem().r32(a[2] + 16);
            std::string path = pathp ? k.str(pathp) : "";
            std::string t = std::string(40, '0') + ";00000000;00000000;" + cls + ";" + path;
            if (t.size() > 2000) t.resize(2000);
            ok = tok && k.mem().write(tok, t.c_str(), t.size() + 1);
            break;
        }
        case 6: case 7: case 8: ok = true; break;
        default: break;
        }
    } else if (pol == "AMFI") {
        // Call 90 (AMFI_SYSCALL_CHECK_DYLD_POLICY_SELF): { u64 input_flags; u64 out_flags_ptr; }
        // iOS 13 dyld calls this at startup and aborts on ENOSYS.
        if (a[1] == 90 && a[2]) {
            uint64_t out_ptr = 0;
            if (k.mem().read(a[2] + 8, &out_ptr, 8) && out_ptr) {
                uint64_t flags = 0x7f;   // allow @path, env vars, custom cache, fallback, print, insert, interpose
                ok = k.mem().write((uint32_t)out_ptr, &flags, 8);
            }
        }
    }
    if (!ok || (a[1] != 2 && n++ < 30)) {
        static std::mutex mlog_mu;
        static std::map<std::pair<std::string, uint32_t>, int> seen;
        std::lock_guard<std::mutex> g(mlog_mu);
        int& cnt = seen[{pol, a[1]}];
        if (cnt++ < 5) fprintf(stderr, "[bsd] [%d %s] __mac_syscall(\"%s\", %u, 0x%x) -> %s\n", k.task().pid, k.task().exe.c_str(), pol.c_str(), a[1], a[2], ok ? "ok" : "ENOSYS");
    }
    return ok ? Ret::ok(0) : Ret::fail(78);
}
// fsctl: no filesystem controls here.
Ret sys_fsctl_enotty(Kernel&, const uint32_t*) { return Ret::fail(25); }

}  // namespace

void register_bsd_ios6(SyscallTable& t) {
    // fileport_* moved to 430/431 and pid_suspend/resume/hibernate/shutdown_sockets to 433..436.
    for (int n : {430, 431, 434, 435}) { t.bsd.erase(n); t.bsd_names.erase(n); }
    register_bsd_psynch(t);
    t.bsd[369] = sys_kevent64_ios6;
    t.bsd[430] = sys_fileport_makeport;
    t.bsd[431] = sys_fileport_makefd;
    t.bsd[242] = sys_fsctl_enotty;
    t.bsd[381] = sys_mac_syscall_log;
    t.bsd[433] = sys_pid_suspend;
    t.bsd[434] = sys_pid_resume;
    t.bsd[435] = sys_ok;         // pid_hibernate
    t.bsd[436] = sys_ok;         // pid_shutdown_sockets
    t.bsd_names[369] = "kevent64";
    t.bsd_names[430] = "fileport_makeport";
    t.bsd_names[431] = "fileport_makefd";
    t.bsd_names[433] = "pid_suspend";
    t.bsd_names[434] = "pid_resume";
    t.bsd_names[435] = "pid_hibernate";
    t.bsd_names[436] = "pid_shutdown_sockets";
    g_open = t.bsd.at(5);
    g_close = t.bsd.at(6);
    g_csops = t.bsd.at(169);
    t.bsd[170] = sys_csops_audittoken;
    t.bsd[216] = sys_open_dprotected;
    t.bsd[285] = sys_settid;
    t.bsd[286] = sys_gettid;
    t.bsd[180] = sys_ok;         // kdebug_trace: CA/UIKit signposts every frame; no tracing here
    t.bsd_names[180] = "kdebug_trace";
    t.bsd[322] = sys_ok;         // iopolicysys
    t.bsd[323] = sys_ok;         // process_policy
    t.bsd[357] = sys_getaudit_addr;
    t.bsd[373] = sys_ledger;
    t.bsd[428] = sys_audit_session_self;
    t.bsd[432] = sys_audit_session_port;
    t.bsd[440] = sys_ok;         // memorystatus_control
    t.bsd[441] = sys_guarded_open;
    t.bsd[442] = sys_guarded_close;
    t.bsd_names[170] = "csops_audittoken";
    t.bsd_names[216] = "open_dprotected_np";
    t.bsd_names[285] = "settid";
    t.bsd_names[286] = "gettid";
    t.bsd_names[322] = "iopolicysys";
    t.bsd_names[357] = "getaudit_addr";
    t.bsd_names[303] = "psynch_cvbroad";
    t.bsd_names[305] = "psynch_cvwait";
    t.bsd_names[312] = "psynch_cvclrprepost";
    t.bsd_names[323] = "process_policy";
    t.bsd_names[373] = "ledger";
    t.bsd_names[432] = "audit_session_port";
    t.bsd_names[438] = "shared_region_map_and_slide_np";
    t.bsd_names[439] = "kas_info";
    t.bsd_names[440] = "memorystatus_control";
    t.bsd_names[441] = "guarded_open_np";
    t.bsd_names[442] = "guarded_close_np";
}

}  // namespace kern
