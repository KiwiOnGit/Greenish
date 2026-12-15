// iOS 13.x (xnu-6153) syscall table: ios8_table + iOS 9..13 deltas.
#include "kern/kernel.h"
#include "kern/task.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <unordered_map>

namespace kern {
namespace {

// ulock_wait(uint32_t operation, void* addr, uint64_t value, uint32_t timeout_us)
// ulock_wake(uint32_t operation, void* addr, uint64_t wake_value)
// Used heavily by os_unfair_lock and libdispatch in iOS 10+.
struct UlockWaiter {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t gen = 0;
};
struct UlockTable {
    std::mutex mu;
    std::unordered_map<uint64_t, std::shared_ptr<UlockWaiter>> map;
    std::shared_ptr<UlockWaiter> get(uint64_t key) {
        std::lock_guard<std::mutex> g(mu);
        auto& p = map[key];
        if (!p) p = std::make_shared<UlockWaiter>();
        return p;
    }
};
UlockTable& ulocks() { static UlockTable t; return t; }

// Key combines task address space identity and guest address.
uint64_t ulock_key(Kernel& k, uint32_t addr) {
    return ((uint64_t)(uintptr_t)&k.mem() << 16) ^ (uint64_t)addr;
}

Ret sys_ulock_wait(Kernel& k, const uint32_t* a) {
    const uint32_t op = a[0] & 0xff;
    const uint32_t addr = a[1];
    const uint64_t val = k.cpu().is64() ? k.cpu().xreg(2) : (uint64_t)a[2];
    const uint32_t timeout_us = k.cpu().is64() ? (uint32_t)k.cpu().xreg(3) : a[3];
    if (!addr) return Ret::fail(EINVAL);

    auto w = ulocks().get(ulock_key(k, addr));
    std::unique_lock<std::mutex> lk(w->mu);
    uint64_t g = w->gen;

    // Compare-and-wait: validate operation before sleeping.
    if (op < 1 || op > 6) return Ret::fail(EINVAL);
    const bool no_errno = (a[0] & 0x01000000u) != 0;   // ULF_NO_ERRNO
    auto fail_ret = [&](int e) { return no_errno ? Ret::ok(-e) : Ret::fail(e); };
    auto still_matches = [&]() -> bool {
        // UL_COMPARE_AND_WAIT(1), UL_UNFAIR_LOCK(2), UL_COMPARE_AND_WAIT_SHARED(3): 32-bit.
        // UL_UNFAIR_LOCK64_SHARED(4), UL_COMPARE_AND_WAIT64(5), UL_COMPARE_AND_WAIT64_SHARED(6): 64-bit.
        if (op == 4 || op == 5 || op == 6) {
            uint64_t cur = 0;
            return k.mem().read(addr, &cur, 8) && cur == val;
        }
        uint32_t cur = 0;
        return k.mem().read(addr, &cur, 4) && cur == (uint32_t)val;
    };
    if (!still_matches()) return Ret::ok(0);

    if (timeout_us > 0) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
        for (;;) {
            auto pred = [&] { return w->gen != g || k.task().exiting; };
            if (w->cv.wait_until(lk, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(2)), pred))
                return Ret::ok(0);
            if (!still_matches() || k.task().exiting) return Ret::ok(0);
            if (std::chrono::steady_clock::now() >= deadline) return fail_ret(ETIMEDOUT);
        }
    } else {
        for (;;) {
            auto pred = [&] { return w->gen != g || k.task().exiting; };
            if (w->cv.wait_for(lk, std::chrono::milliseconds(2), pred))
                return Ret::ok(0);
            if (!still_matches() || k.task().exiting) return Ret::ok(0);
        }
    }
}

Ret sys_ulock_wake(Kernel& k, const uint32_t* a) {
    const uint32_t flags = a[0];
    const uint32_t addr = a[1];
    if (!addr) return Ret::fail(EINVAL);
    auto w = ulocks().get(ulock_key(k, addr));
    {
        std::lock_guard<std::mutex> lk(w->mu);
        w->gen++;
    }
    if (flags & 0x00000100 /* ULF_WAKE_ALL */) w->cv.notify_all();
    else w->cv.notify_one();
    return Ret::ok(0);
}

// work_interval_ctl(uint32_t operation, uint64_t work_interval_id, void* arg, size_t len)
Ret sys_work_interval_ctl(Kernel& k, const uint32_t* a) {
    const uint32_t op = a[0];
    const uint32_t arg = k.cpu().is64() ? (uint32_t)k.cpu().xreg(2) : a[3];
    const uint32_t len = k.cpu().is64() ? (uint32_t)k.cpu().xreg(3) : a[4];
    static std::atomic<uint64_t> next_id{1};
    if (op == 4 /* WORK_INTERVAL_OPERATION_CREATE2 */ && arg && len >= 16) {
        uint64_t id = next_id.fetch_add(1, std::memory_order_relaxed);
        uint32_t create_flags = 0;
        k.mem().read(arg + 12, &create_flags, 4);
        uint32_t port_name = 0;
        if (create_flags & 0x100 /* WORK_INTERVAL_FLAG_JOINABLE */) {
            std::lock_guard<std::mutex> g(k.ipc.mu);
            auto p = k.ipc.new_port("work_interval");
            p->srights = 1;
            port_name = k.ipc.insert(k.task(), ipc::Right{p, ipc::PORT_SEND});
        }
        k.mem().write(arg, &id, 8);
        k.mem().write(arg + 8, &port_name, 4);
    }
    return Ret::ok(0);
}

Ret sys_getentropy(Kernel& k, const uint32_t* a) {
    uint32_t buf = a[0], len = a[1];
    if (len > 256) return Ret::fail(EINVAL);
    if (!len) return Ret::ok(0);
    uint8_t tmp[256];
    arc4random_buf(tmp, len);
    return k.mem().write(buf, tmp, len) ? Ret::ok(0) : Ret::fail(EFAULT);
}

Ret sys_abort_with_payload(Kernel& k, const uint32_t* a) {
    uint32_t ns = a[0];
    uint64_t code = k.cpu().is64() ? k.cpu().xreg(1) : a[1];
    uint32_t reason_p = k.cpu().is64() ? (uint32_t)k.cpu().xreg(4) : a[4];
    std::string reason = reason_p ? k.str(reason_p) : "";
    uint32_t tls = k.cpu().tls();
    uint64_t sig0 = 0;
    if (tls >= 0xe0) k.mem().read(tls - 0xe0, &sig0, 8);
    fprintf(stderr, "[kern] pid %d (%s) abort_with_payload(ns=%u, code=0x%llx, reason=\"%s\") tid=%llu tls=0x%x sig=0x%llx x0=0x%llx lr=0x%llx",
            k.task().pid, k.task().exe.c_str(), ns, (unsigned long long)code, reason.c_str(),
            (unsigned long long)k.thread().tid, tls, (unsigned long long)sig0,
            (unsigned long long)k.cpu().xreg(0), (unsigned long long)k.cpu().xreg(30));
    if (k.cpu().is64()) {
        uint64_t fp = k.cpu().xreg(29);
        fprintf(stderr, " bt:");
        for (int i = 0; i < 8 && (fp >> 32) == 1 && !(fp & 7); i++) {
            uint64_t fr[2] = {};
            if (!k.mem().read((uint32_t)fp, fr, 16)) break;
            fprintf(stderr, " 0x%llx", (unsigned long long)fr[1]);
            if (fr[0] <= fp) break;
            fp = fr[0];
        }
    }
    fprintf(stderr, "\n");
    k.task().exiting = true;
    k.cpu().halt();
    return Ret::ok(0);
}

Ret sys_terminate_with_payload(Kernel& k, const uint32_t* a) {
    int32_t pid = (int32_t)a[0];
    uint32_t ns = a[1];
    uint64_t code = k.cpu().is64() ? k.cpu().xreg(2) : a[2];
    uint32_t reason_p = k.cpu().is64() ? (uint32_t)k.cpu().xreg(5) : a[5];
    std::string reason = reason_p ? k.str(reason_p) : "";
    fprintf(stderr, "[kern] pid %d terminate_with_payload(target=%d, ns=%u, code=0x%llx, reason=\"%s\")\n",
            k.task().pid, pid, ns, (unsigned long long)code, reason.c_str());
    return Ret::ok(0);
}

Ret sys_os_fault_with_payload(Kernel& k, const uint32_t* a) {
    uint32_t ns = a[0];
    uint64_t code = k.cpu().is64() ? k.cpu().xreg(1) : a[1];
    uint32_t reason_p = k.cpu().is64() ? (uint32_t)k.cpu().xreg(4) : a[4];
    std::string reason = reason_p ? k.str(reason_p) : "";
    fprintf(stderr, "[kern] pid %d (%s) os_fault_with_payload(ns=%u, code=0x%llx, reason=\"%s\")\n",
            k.task().pid, k.task().exe.c_str(), ns, (unsigned long long)code, reason.c_str());
    return Ret::ok(0);
}

// persona(uint32_t operation, uint32_t flags, struct kpersona_info *info, uid_t *id, size_t *idlen)
// Single default mobile persona (id=1000, type=PERSONA_DEFAULT(5), uid/gid=501).
Ret sys_persona(Kernel& k, const uint32_t* a) {
    const uint32_t op = a[0];
    const uint32_t info_p = a[2], id_p = a[3], idlen_p = a[4];
    const uint32_t kDefaultId = 1000;
    auto write_size = [&](uint32_t p, uint64_t v) {
        if (!p) return;
        if (k.cpu().is64()) k.mem().write(p, &v, 8);
        else { uint32_t v32 = (uint32_t)v; k.mem().write(p, &v32, 4); }
    };
    switch (op) {
    case 1:   // PERSONA_OP_ALLOC
        if (id_p) k.mem().write(id_p, &kDefaultId, 4);
        return Ret::ok(0);
    case 2:   // PERSONA_OP_DEALLOC
        return Ret::ok(0);
    case 3:   // PERSONA_OP_GET
        if (id_p) k.mem().write(id_p, &kDefaultId, 4);
        write_size(idlen_p, 1);
        return Ret::ok(0);
    case 4:   // PERSONA_OP_INFO
    case 5: { // PERSONA_OP_PIDINFO
        if (!info_p) return Ret::fail(EINVAL);
        struct {
            uint32_t version;
            uint32_t id;
            int32_t type;
            uint32_t gid;
            uint32_t ngroups;
            uint32_t groups[16];
            uint32_t gmuid;
            char name[256];
        } pi{};
        pi.version = 1;
        pi.id = kDefaultId;
        pi.type = 5;   // PERSONA_DEFAULT
        pi.gid = 501;
        pi.gmuid = 501;
        strncpy(pi.name, "mobile", sizeof(pi.name) - 1);
        return k.mem().write(info_p, &pi, sizeof(pi)) ? Ret::ok(0) : Ret::fail(EFAULT);
    }
    case 6:   // PERSONA_OP_FIND
    case 8:   // PERSONA_OP_FIND_BY_TYPE
        if (id_p) k.mem().write(id_p, &kDefaultId, 4);
        write_size(idlen_p, 1);
        return Ret::ok(1);
    default:
        return Ret::fail(ENOTSUP);
    }
}

}  // namespace

const SyscallTable& ios13_table() {
    static SyscallTable t = [] {
        SyscallTable s = ios8_table();
        // kdebug_typefilter(177), kdebug_trace64(178), kdebug_trace_string(179)
        s.bsd[177] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOTSUP); };
        s.bsd_names[177] = "kdebug_typefilter";
        s.bsd[178] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[178] = "kdebug_trace64";
        s.bsd[179] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[179] = "kdebug_trace_string";
        // kevent_qos(374), kevent_id(375)
        s.bsd[374] = sys_kevent_qos;
        s.bsd_names[374] = "kevent_qos";
        s.bsd[375] = sys_kevent_id;
        s.bsd_names[375] = "kevent_id";
        // fsgetpath(427): volfs not modeled
        s.bsd[427] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOTSUP); };
        s.bsd_names[427] = "fsgetpath";
        // memorystatus_get_level(453): report 50% available memory
        s.bsd[453] = [](Kernel& k, const uint32_t* a) {
            int32_t level = 50;
            return a[0] && k.mem().write(a[0], &level, 4) ? Ret::ok(0) : Ret::fail(EFAULT);
        };
        s.bsd_names[453] = "memorystatus_get_level";
        // coalition_info(459): flavor 1 = COALITION_INFO_RESOURCE_USAGE (out), 2/3 = SET_NAME/SET_EFFICIENCY (in)
        s.bsd[459] = [](Kernel& k, const uint32_t* a) {
            if (a[0] == 1 && a[2] && a[3]) {
                uint32_t sz = k.mem().r32(a[3]);
                if (sz && sz <= 4096) {
                    std::vector<uint8_t> z(sz, 0);
                    k.mem().write(a[2], z.data(), sz);
                }
            }
            return Ret::ok(0);
        };
        s.bsd_names[459] = "coalition_info";
        // thread_selfusage(482)
        s.bsd[482] = [](Kernel&, const uint32_t*) { return Ret::ok64(0); };
        s.bsd_names[482] = "thread_selfusage";
        // csrctl(483): SIP/CSR status — return ENOTSUP / 0
        s.bsd[483] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOTSUP); };
        s.bsd_names[483] = "csrctl";
        // persona(494): single default mobile persona (required by containermanagerd)
        s.bsd[494] = sys_persona;
        s.bsd_names[494] = "persona";
        // work_interval_ctl(499): QuartzCore CARenderServer render thread
        s.bsd[499] = sys_work_interval_ctl;
        s.bsd_names[499] = "work_interval_ctl";
        // getentropy(500)
        s.bsd[500] = sys_getentropy;
        s.bsd_names[500] = "getentropy";
        // ulock_wait(515), ulock_wake(516)
        s.bsd[515] = sys_ulock_wait;
        s.bsd_names[515] = "ulock_wait";
        s.bsd[516] = sys_ulock_wake;
        s.bsd_names[516] = "ulock_wake";
        // terminate_with_payload(520), abort_with_payload(521), os_fault_with_payload(529)
        s.bsd[520] = sys_terminate_with_payload;
        s.bsd_names[520] = "terminate_with_payload";
        s.bsd[521] = sys_abort_with_payload;
        s.bsd_names[521] = "abort_with_payload";
        s.bsd[525] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[525] = "net_qos_guideline";
        s.bsd[529] = sys_os_fault_with_payload;
        s.bsd_names[529] = "os_fault_with_payload";
        s.bsd[530] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[530] = "kqueue_workloop_ctl";
        s.bsd[532] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[532] = "coalition_ledger";
        s.bsd[533] = [](Kernel&, const uint32_t*) { return Ret::ok(0); };
        s.bsd_names[533] = "log_data";
        s.bsd[534] = [](Kernel&, const uint32_t*) { return Ret::ok(2048); };
        s.bsd_names[534] = "memorystatus_available_memory";
        s.bsd[535] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOTSUP); };
        s.bsd_names[535] = "objc_bp_assist_cfg_np";
        return s;
    }();
    return t;
}

}  // namespace kern
