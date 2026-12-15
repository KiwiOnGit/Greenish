// Processes: fork / vfork / posix_spawn / execve / wait4 / kill, task death and zombies,
// process groups, signal delivery (ARM sigframe + sigreturn) and ITIMER_REAL.
//
// Every guest process is a Task in this host process. fork copies the parent's address space
// copy-on-write (one mach_vm_remap of the 4 GB reservation; MAP_SHARED regions stay shared),
// shares the open file descriptions, and carries only the special ports over (XNU rules).
#include <fcntl.h>
#if defined(__APPLE__) && !defined(IOS_USER_COOPERATIVE)
#include <pthread.h>
// <mach/mach.h> defines KERN_* macros that clash with ipc.h: declare the two calls task_times_us needs.
extern "C" int thread_info(unsigned thread, int flavor, int* info, unsigned* count);
extern "C" unsigned pthread_mach_thread_np(pthread_t);
#endif
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <map>
#include <chrono>
#include <cstdio>
#include <thread>

#include "kern/qos.h"
#include "kern/abi64.h"
#include "kern/kernel.h"
#include "kern/hostio.h"
#include "kern/timerq.h"
#include "host/perf.h"
#ifdef IOS_USER_VFS_EXTERN
#include "kern/vfsops.h"
#endif
#include "profile/profile.h"

namespace kern {

std::string open_write_path(Kernel& k, const std::string& g, const std::string& cwd, int flags);   // kern/bsd_file.cpp

namespace {

#ifdef IOS_USER_VFS_EXTERN
// Web: Vfs::resolve returns the guest path; the exec check and spawn file actions open through
// the vfs (flags are the guest's Darwin values), handles go through hostio. Shadows the host
// calls for this file only.
int web_stat(const char* p, struct stat* st) {
    vfsops::GStat g;
    int r = vfsops::stat(p, "/", true, &g);
    if (r < 0) { errno = -r; return -1; }
    *st = {};
    st->st_mode = g.mode;
    st->st_size = (off_t)g.size;
    return 0;
}
int open(const char* p, int flags, unsigned mode = 0) {
    int h = vfsops::open(p, "/", flags, mode, 022, nullptr);
    if (h < 0) { errno = -h; return -1; }
    return h;
}
using hostio::close;
using hostio::pread;
#define stat(p, st) web_stat(p, st)   // function-like: `struct stat` is untouched
#endif

constexpr int kSIGKILL = 9, kSIGCHLD = 20, kSIGALRM = 14, kSIGSTOP = 17, kSIGCONT = 19;
constexpr uint32_t kSA_ONSTACK = 1, kSA_RESETHAND = 4, kSA_NODEFER = 0x10, kSA_SIGINFO = 0x40, kSA_NOCLDSTOP = 8, kSA_NOCLDWAIT = 0x20;
constexpr int kWNOHANG = 1, kWUNTRACED = 2, kWEXITED = 4, kWSTOPPED = 8, kWCONTINUED = 0x10, kWNOWAIT = 0x20;
constexpr int kCLD_EXITED = 1, kCLD_KILLED = 2, kCLD_DUMPED = 3, kCLD_STOPPED = 5, kCLD_CONTINUED = 6;
constexpr uint32_t kStopMask = (1u << 16) | (1u << 17) | (1u << 20) | (1u << 21);   // SIGSTOP 17, SIGTSTP 18, SIGTTIN 21, SIGTTOU 22
constexpr uint32_t kContBit = 1u << 18;                                              // SIGCONT 19

uint64_t now_ns() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::vector<std::string> read_strv(Kernel& k, uint32_t a) {
    std::vector<std::string> v;
    if (!a) return v;
    const bool w = k.mem().is64;   // 64-bit task: 8-byte pointers (window addresses, low half = offset)
    for (int i = 0; i < 4096; i++) {
        uint32_t p = 0;
        if (w) { uint64_t q = 0; k.mem().read(a + 8 * (uint32_t)i, &q, 8); if (!q) break; p = (uint32_t)q; }
        else p = k.mem().r32(a + 4 * i);
        if (!p) break;
        v.push_back(k.mem().read_cstr(p, 65536));
    }
    return v;
}

bool is_default_ignored(int sig) { return sig == kSIGCHLD || sig == 16 /*URG*/ || sig == 28 /*WINCH*/ || sig == 29 /*INFO*/ || sig == 19 /*CONT*/; }
bool is_default_stop(int sig) { return sig == kSIGSTOP || sig == 18 || sig == 21 || sig == 22; }
// SA_CORE signals: QUIT 3, ILL 4, TRAP 5, ABRT 6, EMT 7, FPE 8, BUS 10, SEGV 11, SYS 12.
bool is_core_signal(int sig) { return sig == 3 || sig == 4 || sig == 5 || sig == 6 || sig == 7 || sig == 8 || sig == 10 || sig == 11 || sig == 12; }
// Session leader's pid; a parentless task is its own session.
int eff_sid(const Task& t) { return t.sid ? t.sid : t.pid; }
std::map<int, std::string>& session_logins();
bool is_sess_leader(const Task& t) { return t.sid != 0 && t.sid == t.pid; }

// exec semantics for signal handlers: caught signals go back to the default.
void reset_caught(Task& t) {
    for (auto& s : t.sig)
        if (s.handler > 1) s = SigAction{};
}

std::string strv_join(const std::vector<std::string>& v) {
    std::string s;
    for (auto& x : v) { if (!s.empty()) s += ' '; s += x; }
    return s;
}

// What fork / posix_spawn carry over beyond create_task's cwd, umask, ids and signal actions
// (session, groups, limits, nice, code-signing flags). Ipc::mu held.
void inherit_state(Task& c, const Task& p) {
    c.sid = eff_sid(p);
    c.svuid = p.svuid; c.svgid = p.svgid; c.sugid = p.sugid;
    c.groups = p.groups;
    memcpy(c.rlim_cur, p.rlim_cur, sizeof c.rlim_cur);
    memcpy(c.rlim_max, p.rlim_max, sizeof c.rlim_max);
    c.nice = p.nice; c.darwin_bg = p.darwin_bg;
    c.csflags = p.csflags;
    // xnu ipc_task_init: a child task starts with copies of its parent's registered ports (mach_ports_register).
    // iOS 8 launchd hands xpcproxy its bootstrap port this way (libxpc: "Invalid bootstrap port" without it).
    for (int i = 0; i < 3; i++) c.registered[i] = p.registered[i];
}

// --- fork ---
// An App Store app runs in the container sandbox profile, which denies process-fork: fork and vfork fail
// with EPERM there (the Sandbox kext's MAC hook, not xnu's fork1 itself). Apps rely on it -- fork()
// succeeding is a common jailbreak check -- and a child that does run goes on through the app's own code.
// Fruit Ninja's child re-ran its game setup with the parent's GL context handle and broke the parent's
// textures about a minute into every round. PURPLISH_APP_FORK=1 lets apps fork (a jailbroken device's).
static bool app_fork_denied(const Task& p) {
    static const bool allow = [] { const char* e = getenv("PURPLISH_APP_FORK"); return e && atoi(e) != 0; }();
    if (allow) return false;
    const std::string& e = p.exe;
    return e.find("/var/mobile/Applications/") != std::string::npos ||
           e.find("/Containers/Bundle/Application/") != std::string::npos;
}

Ret do_fork(Kernel& k, bool vfork) {
    Task& p = k.task();
    if (app_fork_denied(p)) {
        static unsigned said;
        if (said++ < 8) fprintf(stderr, "[proc] %d %s: %s denied (app sandbox): EPERM\n", p.pid, p.exe.c_str(), vfork ? "vfork" : "fork");
        return Ret::fail(EPERM);
    }
    auto t0 = now_ns();
    auto m = std::make_unique<mem::GuestMem>();
#ifdef IOSUSER_SOFTMEM
    k.fork_quiesce(p, true);
    m->fork_from(*p.mem);
    k.fork_quiesce(p, false);
#else
    m->fork_from(*p.mem);
#endif
    cpu::Context ctx;
    k.cpu().save(ctx);
    ctx.cpsr &= ~(1u << 29);   // carry clear: success
    ctx.r[1] = 1;              // libSystem's fork stub: r1 != 0 in the child
    if (ctx.is64) { ctx.a64.pstate &= ~(1u << 29); ctx.a64.x[1] = 1; }   // A64: same in x1
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    Task* c = k.create_task(m.get(), p.exe, &p);
    inherit_state(*c, p);
    c->own_mem = std::move(m);
    c->fds.copy_from(p.fds, true);
    c->threadstart = p.threadstart;
    c->wq_fineprio = p.wq_fineprio;
    c->wqthread = p.wqthread;
    c->targconc = p.targconc;
    c->dispatchqueue_offset = p.dispatchqueue_offset;
    c->pthsize = p.pthsize;
    c->mmap_hint = p.mmap_hint;
    ctx.r[0] = (uint32_t)c->pid;
    if (ctx.is64) ctx.a64.x[0] = (uint32_t)c->pid;
    uint32_t mask = k.thread().sigmask;
    Thread* nt = k.create_thread(*c, true, [ctx](cpu::Cpu& cc) { cc.load(ctx); });
    nt->sigmask = mask;
    auto us = (now_ns() - t0) / 1000;
    fprintf(stderr, "[proc] %d %s: %s -> child pid %d (%llu us) t=%.3f\n", p.pid, p.exe.c_str(), vfork ? "vfork" : "fork", c->pid, (unsigned long long)us, perf::t_s());
    return Ret::ok64((int64_t)(uint32_t)c->pid);   // r1 = 0 in the parent
}
Ret sys_fork(Kernel& k, const uint32_t*) { return do_fork(k, false); }
Ret sys_vfork(Kernel& k, const uint32_t*) { return do_fork(k, true); }

// --- exec in place ---
// File checks of execve / SETEXEC: exists, regular file, Mach-O magic. 0 or an errno.
int check_exec(Kernel& k, Task& t, const std::string& path) {
    std::string guest = k.vfs.canonical(path, t.cwd);
    struct stat st;
    std::string host = k.vfs.resolve(guest);
    if (stat(host.c_str(), &st) < 0) return errno;
    if (!S_ISREG(st.st_mode)) return EACCES;
    int fd = open(host.c_str(), O_RDONLY);
    uint32_t magic = 0;
    if (fd >= 0) { pread(fd, &magic, 4, 0); close(fd); }
    if (magic != 0xfeedface && magic != 0xbebafeca && !(magic == 0xfeedfacf && profile::dev().arm64)) return ENOEXEC;
    return 0;
}

// xnu imgact_shell_script: a file starting "#!interp [arg]" runs as execve(interp, [interp, arg, path, argv[1..]]).
// The line is at most 512 bytes; blanks around the interpreter and the argument are skipped, and the argument
// is the rest of the line (one string). One level only: the interpreter must be an image (check_exec).
// Returns 0 (path/argv rewritten, or untouched when the file is no script) or an errno.
static int expand_shebang(Kernel& k, Task& t, std::string& path, std::vector<std::string>& argv) {
    std::string host = k.vfs.resolve(k.vfs.canonical(path, t.cwd));
    struct stat st;
    if (stat(host.c_str(), &st) < 0 || !S_ISREG(st.st_mode)) return 0;
    int fd = open(host.c_str(), O_RDONLY);
    if (fd < 0) return 0;
    char buf[515];
    ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
    close(fd);
    if (n < 2 || buf[0] != '#' || buf[1] != '!') return 0;
    std::string line(buf + 2, (size_t)n - 2);
    size_t nl = line.find('\n');
    if (nl == std::string::npos) { if (line.size() > 512 - 2) return ENOEXEC; } else line.resize(nl);
    auto isws = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
    size_t i = 0;
    while (i < line.size() && isws(line[i])) i++;
    size_t j = i;
    while (j < line.size() && !isws(line[j])) j++;
    if (j == i) return ENOEXEC;
    std::string interp = line.substr(i, j - i);
    while (j < line.size() && isws(line[j])) j++;
    size_t e = line.size();
    while (e > j && isws(line[e - 1])) e--;
    std::string arg = line.substr(j, e - j);
    std::vector<std::string> nv{interp};
    if (!arg.empty()) nv.push_back(arg);
    nv.push_back(path);
    for (size_t a = 1; a < argv.size(); a++) nv.push_back(argv[a]);
    argv = std::move(nv);
    path = interp;
    return 0;
}

// xnu exec_handle_sugid: a set-user-ID image runs with its owner as effective (and saved) uid. File
// ownership is not tracked (chown is not stored), so the owner is taken to be root, which it is for the
// setuid binaries on the device (login, su, passwd, cydo; on the stock rootfs only scselect).
static void apply_setuid_image(Kernel& k, Task& t, const std::string& guest) {
    if (k.vfs.is_setuid(k.vfs.resolve(guest))) {
        t.euid = t.svuid = 0;
        fprintf(stderr, "[proc] %d %s: set-user-ID root\n", t.pid, guest.c_str());
    }
}

Ret exec_in_place(Kernel& k, const std::string& path, const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                  const char* how) {
    Task& t = k.task();
    Thread& me = k.thread();
    std::string guest = k.vfs.canonical(path, t.cwd);
    if (int e = check_exec(k, t, path)) {
        fprintf(stderr, "[proc] %d %s: %s %s -> %s\n", t.pid, t.exe.c_str(), how, guest.c_str(), strerror(e));
        return Ret::fail(e);
    }
    // Stop every other thread of the task.
    bool drained = false;
    {
        std::unique_lock<std::mutex> lk(k.ipc.mu);
        for (Thread* th : t.threads)
            if (th != &me) {
                th->terminate = true;
                if (th->cpu) th->cpu->halt();
#ifndef IOS_USER_COOPERATIVE
                if (th->hthread) hostio::interrupt(th->hthread);
#endif
            }
        k.ipc.cv.notify_all();
#ifdef IOS_USER_COOPERATIVE
        lk.unlock();
        k.join_threads(t);   // S7: the others are at slice boundaries, end them now
        lk.lock();
#else
        k.ipc.cv.wait_for(lk, std::chrono::seconds(2), [&] { return t.threads.size() == 1; }, ipc::WaitPoint::ThreadDrain);
#endif
        drained = t.threads.size() == 1;
    }
    t.mem->clear();
    // Same GuestMem (and per-task code space) for the new image: drop every old block (never
    // filtered). The code-page bits restart empty only when no other thread can still translate.
    k.invalidate(t, 0, 0xffffffffu, Kernel::Inval::Exec);
    if (drained) t.code_pages.clear();
    cpu::Context ctx;
    std::string err, exe;
    // Debug aid: IOSUSER_EXEC_ENV="<path substr>:VAR=val[,VAR=val][;...]" adds variables to matching execs.
    std::vector<std::string> env2 = envp;
    // iPhone OS 2.x QuartzCore (CADisplayH1Server) draws with the MBX 2D unit unless CA_ENABLE_MBX2D says 0; the
    // MBX (AppleMBXDevice) is not emulated, and with it missing MBX2D jumps to NULL in its first blit. Off, the
    // display server takes CADisplayServer::render_update (software). A guest that sets the variable keeps its own.
    if (profile::os().version[0] == '2' && profile::os().version[1] == '.') {
        bool set = false;
        for (auto& v : env2) set |= v.rfind("CA_ENABLE_MBX2D=", 0) == 0;
        if (!set) env2.push_back("CA_ENABLE_MBX2D=0");
    }
    // Greenish: auto-inject /usr/lib/greenish/greenish_ui.dylib into iOS 8+ SpringBoard when present in VFS.
    if (profile::ios8plus() && guest.find("SpringBoard.app/SpringBoard") != std::string::npos) {
        std::string gp = "/usr/lib/greenish/greenish_ui.dylib";
        std::string hp = k.vfs.resolve(gp);
        struct stat st;
        if (!hp.empty() && lstat(hp.c_str(), &st) == 0) {
            static const std::string ins = "DYLD_INSERT_LIBRARIES=";
            bool merged = false;
            for (auto& old : env2) {
                if (old.rfind(ins, 0) != 0) continue;
                if ((":" + old.substr(ins.size()) + ":").find(":" + gp + ":") == std::string::npos)
                    old += (old.size() > ins.size() ? ":" : "") + gp;
                merged = true;
                break;
            }
            if (!merged) env2.push_back(ins + gp);
        }
    }
    if (const char* ee = getenv("IOSUSER_EXEC_ENV")) {
        std::string spec = ee;
        size_t p = 0;
        while (p < spec.size()) {
            size_t e = spec.find(';', p);
            std::string one = spec.substr(p, e == std::string::npos ? std::string::npos : e - p);
            size_t c = one.find(':');
            if (c != std::string::npos && guest.find(one.substr(0, c)) != std::string::npos) {
                std::string vars = one.substr(c + 1);
                size_t q = 0;
                while (q <= vars.size()) {
                    size_t f = vars.find(',', q);
                    std::string v = vars.substr(q, f == std::string::npos ? std::string::npos : f - q);
                    // dyld keeps only the last DYLD_INSERT_LIBRARIES in envp, so a rule (appcompat.dylib) must join
                    // a guest one (Substrate's launchd posix_spawn hook sets MobileSubstrate.dylib) instead of replacing it.
                    static const std::string ins = "DYLD_INSERT_LIBRARIES=";
                    bool merged = false;
                    if (v.rfind(ins, 0) == 0) {
                        for (auto& old : env2) {
                            if (old.rfind(ins, 0) != 0) continue;
                            std::string add = v.substr(ins.size());
                            if (old.size() > ins.size() && (":" + old.substr(ins.size()) + ":").find(":" + add + ":") == std::string::npos)
                                old += ":" + add;
                            else if (old.size() == ins.size())
                                old += add;
                            merged = true;
                            break;
                        }
                    }
                    if (!v.empty() && !merged) env2.push_back(v);
                    if (f == std::string::npos) break;
                    q = f + 1;
                }
            }
            if (e == std::string::npos) break;
            p = e + 1;
        }
    }
    if (!k.load_image(*t.mem, guest, argv, env2, ctx, err, &exe)) {
        fprintf(stderr, "[proc] %d: %s %s failed after the old image was dropped: %s\n", t.pid, how, guest.c_str(), err.c_str());
        k.exit_task(t, 127);
        return Ret::none();
    }
    fprintf(stderr, "[proc] %d %s: %s %s t=%.3f\n", t.pid, t.exe.c_str(), how, strv_join(argv).c_str(), perf::t_s());
    if (getenv("IOSUSER_TRACE_ENV")) fprintf(stderr, "[proc] %d env: %s\n", t.pid, strv_join(envp).c_str());
    // EVFILT_PROC NOTE_EXEC (xnu proc_knote in exec_mach_imgact). iOS 8 launchd marks a job as past xpcproxy on
    // it; without it a deferred launch_get_running_pid_4SB (SpringBoard/FrontBoard app launch) never gets a reply.
    if (profile::ios8plus()) kq_post_proc(t.pid, 0x20000000u /* NOTE_EXEC */, 0);
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        t.exe = exe;
#ifndef IOS_USER_COOPERATIVE
        qos::note_exe(t);
#endif
        reset_caught(t);
        // xnu exec: the alternate signal stack is dropped, P_EXEC is set, P_SUGID is recomputed (the
        // host rootfs permissions say nothing about setuid bits, so only a credential split counts),
        // code-signing flags start over.
        me.alt_sp = me.alt_size = 0; me.alt_flags = 4;
        t.execed = true;
        apply_setuid_image(k, t, guest);
        t.sugid = t.euid != t.uid || t.egid != t.gid;
        t.csflags = 0x04000001;   // CS_VALID | CS_PLATFORM_BINARY
        t.threadstart = t.wqthread = t.pthsize = 0;
        t.wq_fineprio = false;
        t.targconc = t.dispatchqueue_offset = 0;
        t.wq_open = false;
        t.wq_items.clear();
        t.mmap_hint = 0x00100000;
    }
#ifdef __APPLE__
    {   // host thread name <pid>.<exe>.<tid> follows the new image (perf top= / [jank-thr] / jit_top= names)
        size_t sl = t.exe.rfind('/');
        char nm[64];
        snprintf(nm, sizeof nm, "%d.%.40s.%llu", t.pid, t.exe.c_str() + (sl == std::string::npos ? 0 : sl + 1), (unsigned long long)me.tid);
        pthread_setname_np(nm);
    }
#endif
    psynch_forget_task(k, t);
    t.bkpts.clear();
    t.bkpt_pending.clear();
    t.bkpt_rel.clear();
    t.tracepts.clear();
    k.arm_breakpoints(t);
    t.fds.copy_from(t.fds, false);   // drop close-on-exec fds and kqueues
    // Debug aid: IOSUSER_CONSOLE_EXE=<path substr> sends that program's stdout/stderr to the host's stderr.
    if (const char* ce = getenv("IOSUSER_CONSOLE_EXE"); ce && *ce && guest.find(ce) != std::string::npos) {
        t.fds.install_at(1, std::make_shared<HostFile>(2, true));
        t.fds.install_at(2, std::make_shared<HostFile>(2, true));
    }
    me.exec_ctx = ctx;
    me.exec_pending = true;
    k.cpu().halt();
    return Ret::none();
}

Ret sys_execve(Kernel& k, const uint32_t* a) {
    std::string path = k.str(a[0]);
    std::vector<std::string> argv = read_strv(k, a[1]);
    if (int e = expand_shebang(k, k.task(), path, argv)) return Ret::fail(e);
    return exec_in_place(k, path, argv, read_strv(k, a[2]), "execve");
}

// --- posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* ad, char** argv, char** envp) ---
// _posix_spawn_args_desc (ILP32): {u32 attr_size; attrp; u32 file_actions_size; fap; u32 port_actions_size; pap}
// _posix_spawnattr: {short flags; sigset_t sigdefault @4; sigset_t sigmask @8; pid_t pgroup @12; cpu_type_t binprefs[4] @16; ...}
// _posix_spawn_file_actions: {int alloc; int count; actions[]}, action = {int type; int fd; int oflag; mode_t mode; char path[1024]}
// _posix_spawn_port_actions: {int alloc; int count; {int type; mach_port_t port; u32 mask; int which}[]}
constexpr uint16_t kPS_RESETIDS = 0x1, kPS_SETPGROUP = 0x2, kPS_SETSIGDEF = 0x4, kPS_SETSIGMASK = 0x8, kPS_SETEXEC = 0x40,
                   kPS_START_SUSPENDED = 0x80, kPS_CLOEXEC_DEFAULT = 0x4000;

// File actions, in order, on `fds` (the child's table, or a copy of the caller's for SETEXEC). 0 or the
// errno of the first failing action (xnu: posix_spawn returns it and no child exists).
int apply_file_actions(Kernel& k, FdTable& fds, const std::string& cwd, uint32_t umask, uint32_t fap, uint32_t fa_size) {
    if (!fap) return 0;
    uint32_t alloc = k.mem().r32(fap), count = k.mem().r32(fap + 4);
    // sizeof(_psfa_action_t) = 1040 (ILP32 and LP64). The size passed may cover only the used entries
    // (iOS 8 libc: PSF_ACTIONS_SIZE(count), alloc 4 count 3), so never derive the stride from alloc.
    constexpr uint32_t stride = 1040;
    if (count > alloc || fa_size < 8 + (uint64_t)count * stride) return count ? EINVAL : 0;
    const uint32_t maxfd = std::max<uint32_t>(fds.nofile_cur, 3);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t act = fap + 8 + i * stride;
        uint32_t type = k.mem().r32(act), fd = k.mem().r32(act + 4);
        switch (type) {
        case 0: {  // PSFA_OPEN
            int oflag = (int)k.mem().r32(act + 8);
            uint16_t mode = (uint16_t)k.mem().r32(act + 12);
            std::string gp = k.mem().read_cstr(act + 14, 1024);
            if ((int32_t)fd < 0 || fd >= maxfd) return EBADF;
            bool wr = (oflag & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0;
#ifdef IOS_USER_VFS_EXTERN
            std::string hp = wr ? k.vfs.resolve_write(gp, cwd) : k.vfs.resolve(gp, cwd);
#else
            std::string hp = wr ? open_write_path(k, gp, cwd, oflag) : k.vfs.resolve(gp, cwd);   // copy-up, as open() does
#endif
            int hfd = open(hp.c_str(), oflag & ~O_CLOEXEC, (unsigned)(mode & ~umask & 07777));
            // /dev/console -> host /dev/stderr, as sys_open: a read open of a write-only log redirect fails, and the
            // guest console is ours to give (iOS 8 launchd spawns its boot tasks with stdin = /dev/console).
            if (hfd < 0 && (errno == EACCES || errno == ENOENT || errno == EPERM) && hp == "/dev/stderr") {
                hfd = dup(STDERR_FILENO);
                if (hfd < 0) hfd = open("/dev/null", O_RDWR);
            }
            if (k.trace || hfd < 0) fprintf(stderr, "[proc] spawn file action open(%s, 0x%x) -> fd %u%s\n", gp.c_str(), oflag, fd, hfd < 0 ? " FAILED" : "");
            if (hfd < 0) return errno;
            fds.install_at((int)fd, std::make_shared<HostFile>(hfd), (oflag & O_CLOEXEC) != 0);
            break;
        }
        case 1:  // PSFA_CLOSE
            if (!fds.get((int)fd)) return EBADF;
            fds.close((int)fd);
            break;
        case 2: {  // PSFA_DUP2
            uint32_t nfd = k.mem().r32(act + 8);
            auto f = fds.get((int)fd);
            if (!f || nfd >= maxfd) return EBADF;
            if (nfd == fd) {   // dup2(fd, fd): keep it open across the exec
                std::lock_guard<std::mutex> g(fds.mu);
                if (fd < fds.v.size()) fds.v[fd].cloexec = false;
            } else {
                fds.install_at((int)nfd, f);
            }
            break;
        }
        case 3: {  // PSFA_INHERIT
            if (!fds.get((int)fd)) return EBADF;
            std::lock_guard<std::mutex> g(fds.mu);
            if (fd < fds.v.size()) fds.v[fd].cloexec = false;
            break;
        }
        default:
            fprintf(stderr, "[proc] spawn: unknown file action %u (#%u of %u, alloc %u, stride %u, size %u)\n", type, i, count, alloc, stride, fa_size);
            return EINVAL;
        }
    }
    return 0;
}

// pgroup of a SETPGROUP spawn: 0 = the child's own, else an existing group of the caller's session
// (xnu: EPERM otherwise, EINVAL for a negative id). Ipc::mu held.
int check_spawn_pgroup(Kernel& k, Task& p, int32_t pgroup) {
    if (pgroup < 0) return EINVAL;
    if (pgroup == 0) return 0;
    for (auto& tp : k.tasks)
        if (!tp->reaped && tp->pgid == pgroup && eff_sid(*tp) == eff_sid(p)) return 0;
    return EPERM;
}

// Port actions (xnu exec_handle_port_actions) on task `c`, rights named in `p`'s space. Ipc::mu held.
// _posix_spawn_port_actions {int alloc; int count; _ps_port_action_t[]}, each 24 bytes (ILP32 and LP64):
// {pspa_t type; exception_mask_t mask; mach_port_name_t new_port; behavior; flavor; int which}.
// iOS 8 xpcproxy sets the daemon's bootstrap port this way on its posix_spawn(SETEXEC); before this the entries
// were read as 16 bytes (port taken from the mask field), so no special port was ever set.
void apply_port_actions(Kernel& k, Task& c, Task& p, uint32_t pap, uint32_t pa_size) {
    if (!pap) return;
    uint32_t alloc = k.mem().r32(pap), count = k.mem().r32(pap + 4);
    if (count > alloc || pa_size < 8 + (uint64_t)count * 24) return;
    int reg_idx = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t pa = pap + 8 + 24 * i;
        uint32_t type = k.mem().r32(pa), mask = k.mem().r32(pa + 4), name = k.mem().r32(pa + 8);
        uint32_t behavior = k.mem().r32(pa + 12), flavor = k.mem().r32(pa + 16), which = k.mem().r32(pa + 20);
        ipc::Entry* e = p.space.find(name);
        ipc::PortRef port = (e && e->port) ? e->port : nullptr;
        if (type == 0 && which < 8) {   // PSPA_SPECIAL: task_set_special_port
            c.special[which] = port;
        } else if (type == 1) {         // PSPA_EXCEPTION: task_set_exception_ports
            for (int x = 1; x < 14; x++)
                if (mask & (1u << x)) { c.exc[x].port = port; c.exc[x].behavior = behavior; c.exc[x].flavor = flavor; }
        } else if (type == 4 && reg_idx < 3) {   // PSPA_REGISTERED_PORTS: posix_spawnattr_set_registered_ports_np (iOS 13 launchd_cache_loader)
            c.registered[reg_idx++] = port;
        }   // 2 PSPA_AU_SESSION, 3 PSPA_IMP_WATCHPORTS: not modeled
        if (k.trace) fprintf(stderr, "[proc] spawn port action type %u which %u = 0x%x (%s)\n", type, which, name, port ? port->label.c_str() : "null");
    }
}

Ret sys_posix_spawn(Kernel& k, const uint32_t* a) {
    Task& p = k.task();
    std::string path = k.str(a[1]);
    std::vector<std::string> argv = read_strv(k, a[3]), envp = read_strv(k, a[4]);
    if (int e = expand_shebang(k, p, path, argv)) return Ret::fail(e);
    uint32_t ad[6] = {};
    if (a[2] && k.mem().is64) {   // _posix_spawn_args_desc: size_t / pointer fields, 8 bytes each
        uint64_t ad64[6] = {};
        k.mem().read(a[2], ad64, sizeof ad64);
        for (int i = 0; i < 6; i++) ad[i] = (uint32_t)ad64[i];
    } else if (a[2]) k.mem().read(a[2], ad, sizeof ad);
    uint16_t flags = 0;
    uint32_t sigdef = 0, sigmask = k.thread().sigmask;
    int32_t pgroup = 0;
    if (ad[1]) {
        flags = (uint16_t)k.mem().r32(ad[1]);
        sigdef = k.mem().r32(ad[1] + 4);
        if (flags & kPS_SETSIGMASK) sigmask = k.mem().r32(ad[1] + 8) & ~((1u << 8) | (1u << 16));
        pgroup = (int32_t)k.mem().r32(ad[1] + 12);
    }
    if (k.trace) fprintf(stderr, "[proc] posix_spawn %s flags 0x%x fa %u@0x%x pa %u@0x%x\n", path.c_str(), flags, ad[2], ad[3], ad[4], ad[5]);
    if (flags & kPS_SETEXEC) {
        // exec in place, but the attributes and file actions apply first and a failure leaves the caller as it was.
        if (int e = check_exec(k, p, path)) return Ret::fail(e);
        FdTable tmp;
        {   // a copy of the caller's table (shares the open files; kqueues stay: exec keeps them)
            std::lock_guard<std::mutex> g(p.fds.mu);
            tmp.v = p.fds.v;
            tmp.nofile_cur = p.fds.nofile_cur; tmp.nofile_max = p.fds.nofile_max;
        }
        if (flags & kPS_CLOEXEC_DEFAULT) for (auto& e : tmp.v) if (e.f) e.cloexec = true;
        if (int e = apply_file_actions(k, tmp, p.cwd, p.umask, ad[3], ad[2])) return Ret::fail(e);
        {
            std::lock_guard<std::mutex> g(k.ipc.mu);
            if (flags & kPS_SETPGROUP) {
                if (is_sess_leader(p)) return Ret::fail(EPERM);
                if (int e = check_spawn_pgroup(k, p, pgroup)) return Ret::fail(e);
                p.pgid = pgroup ? pgroup : p.pid;
            }
            if (flags & kPS_RESETIDS) { p.euid = p.uid; p.egid = p.gid; }
            if (flags & kPS_SETSIGDEF)
                for (int s = 1; s < 32; s++)
                    if (sigdef & (1u << (s - 1))) p.sig[s] = SigAction{};
            if (flags & kPS_SETSIGMASK) k.thread().sigmask = sigmask;
        }
        {
            std::vector<FdTable::Ent> old;
            {
                std::lock_guard<std::mutex> g(p.fds.mu);
                old.swap(p.fds.v);
                p.fds.v = std::move(tmp.v);
            }
            old.clear();   // closes what the actions dropped
        }
        {
            std::lock_guard<std::mutex> g(k.ipc.mu);
            apply_port_actions(k, p, p, ad[5], ad[4]);   // xnu exec_handle_port_actions: also for SETEXEC
        }
        if (flags & kPS_START_SUSPENDED) {   // the new image parks at its first safe point (a syscall return)
            std::lock_guard<std::mutex> g(k.ipc.mu);
            p.pid_suspended = true;
            k.hold_task(p, 2, true);
        }
        return exec_in_place(k, path, argv, envp, "posix_spawn(SETEXEC)");
    }
    auto m = std::make_unique<mem::GuestMem>();
    cpu::Context ctx;
    std::string err, exe;
    {
        struct stat st;
        if (stat(k.vfs.resolve(path, p.cwd).c_str(), &st) < 0) return Ret::fail(errno);
        if (!S_ISREG(st.st_mode)) return Ret::fail(EACCES);
    }
    // Everything that can fail before a child exists: pgroup, then the file actions on a private copy of
    // the caller's table (adopted by the child below).
    FdTable tmp;
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        if (flags & kPS_SETPGROUP)
            if (int e = check_spawn_pgroup(k, p, pgroup)) return Ret::fail(e);
    }
    tmp.copy_from(p.fds, true);
    if (flags & kPS_CLOEXEC_DEFAULT) for (auto& e : tmp.v) if (e.f) e.cloexec = true;
    if (int e = apply_file_actions(k, tmp, p.cwd, p.umask, ad[3], ad[2])) return Ret::fail(e);
    tmp.copy_from(tmp, false);   // exec: drop close-on-exec
    if (!k.load_image(*m, path, argv, envp, ctx, err, &exe)) {
        fprintf(stderr, "[proc] %d: posix_spawn %s: %s\n", p.pid, path.c_str(), err.c_str());
        return Ret::fail(ENOEXEC);
    }
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    Task* c = k.create_task(m.get(), exe, &p);
    inherit_state(*c, p);
    c->execed = true;
    c->own_mem = std::move(m);
    {
        std::lock_guard<std::mutex> g(c->fds.mu);
        c->fds.v = std::move(tmp.v);
        c->fds.nofile_cur = p.fds.nofile_cur; c->fds.nofile_max = p.fds.nofile_max;
    }
    if (flags & kPS_SETPGROUP) c->pgid = pgroup ? pgroup : c->pid;
    if (flags & kPS_RESETIDS) { c->euid = c->uid; c->egid = c->gid; }
    apply_setuid_image(k, *c, path);
    c->sugid = c->euid != c->uid || c->egid != c->gid;
    k.arm_breakpoints(*c);   // IOSUSER_BKPT, as after execve
    apply_port_actions(k, *c, p, ad[5], ad[4]);
    if (flags & kPS_SETSIGDEF)
        for (int s = 1; s < 32; s++)
            if (sigdef & (1u << (s - 1))) c->sig[s] = SigAction{};
    reset_caught(*c);
    const bool suspended = (flags & kPS_START_SUSPENDED) != 0;
    const bool noop_boot = atoi(profile::os().version) >= 13 && p.pid == 1 &&
                           (c->exe == "/sbin/fsck" || c->exe == "/sbin/mount" ||
                            c->exe == "/usr/libexec/seputil" || c->exe == "/usr/libexec/init_data_protection" ||
                            (c->exe == "/usr/libexec/keybagd" && argv.size() > 1 && argv[1] == "--init"));
    if (suspended) c->pid_suspended = true;
    Kernel* kp = &k;
    Thread* nt = k.create_thread(*c, true, [ctx, kp, c, suspended, noop_boot](cpu::Cpu& cc) {
        cc.load(ctx);
#ifndef IOS_USER_COOPERATIVE
        // POSIX_SPAWN_START_SUSPENDED: no guest instruction runs until pid_resume / SIGCONT (or the task is killed).
        if (suspended) {
            std::unique_lock<std::mutex> l(kp->ipc.mu);
            while (c->pid_suspended && !c->exiting) kp->ipc.cv.wait_key(l, &c->pid_suspended);
        }
        if (noop_boot && !c->exiting) {
            kp->exit_task(*c, 0);
            cc.halt();
        }
#else
        (void)kp; (void)c; (void)suspended; (void)noop_boot;
#endif
    });
    nt->sigmask = sigmask;
#ifdef IOS_USER_COOPERATIVE
    if (suspended) fprintf(stderr, "[proc] spawn: POSIX_SPAWN_START_SUSPENDED not supported on the cooperative scheduler\n");
#endif
    fprintf(stderr, "[proc] %d %s: posix_spawn -> pid %d: %s%s t=%.3f\n", p.pid, p.exe.c_str(), c->pid, strv_join(argv).c_str(), suspended ? " (suspended)" : "", perf::t_s());
    int32_t pid = c->pid;
    lk.unlock();
    if (a[0] && !k.mem().write(a[0], &pid, 4)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

// --- wait4(pid, int* status, options, struct rusage* ru) / waitid(idtype, id, siginfo_t*, options) ---
// CPU time of a task: guest instructions run (IOSUSER_STATS) at ~1 per ns, else the host CPU time of its live
// threads (the time of threads that already exited is lost). Ipc::mu held.
void task_times_us(const Task& t, uint64_t& u, uint64_t& s) {
    u = s = 0;
    uint64_t n = t.insns.load(std::memory_order_relaxed);
    if (n) { u = n / 1000; return; }
#if defined(__APPLE__) && !defined(IOS_USER_COOPERATIVE)
    for (const Thread* th : t.threads) {
        if (!th->hthread) continue;
        int bi[10] = {};   // thread_basic_info: user_time {sec, usec}, system_time {sec, usec}, ...
        unsigned cnt = 10;
        if (thread_info(pthread_mach_thread_np(th->hthread), 3 /* THREAD_BASIC_INFO */, bi, &cnt) == 0) {
            u += (uint64_t)(uint32_t)bi[0] * 1000000 + (uint32_t)bi[1];
            s += (uint64_t)(uint32_t)bi[2] * 1000000 + (uint32_t)bi[3];
        }
    }
#endif
}

// armv7 struct rusage (72 bytes): two timevals, then 14 longs.
void fill_rusage(uint32_t r[18], uint64_t u_us, uint64_t s_us) {
    memset(r, 0, 72);
    r[0] = (uint32_t)(u_us / 1000000); r[1] = (uint32_t)(u_us % 1000000);
    r[2] = (uint32_t)(s_us / 1000000); r[3] = (uint32_t)(s_us % 1000000);
}

struct WaitEvent {
    int pid = 0;        // 0: nothing yet (WNOHANG)
    int status = 0;     // wait4 status word
    int code = 0;       // CLD_*
    int sigstat = 0;    // si_status
    uint32_t uid = 0;
    uint64_t ru_u = 0, ru_s = 0;   // exit events: the child's own and its reaped children's time
};

// type: 0 any child, 1 pid `id`, 2 process group `id`. Returns 0 with `ev` (pid 0 for WNOHANG without an
// event) or an errno. Consumes the event (reaps / marks reported) unless WNOWAIT.
int do_wait(Kernel& k, int type, int id, int options, bool want_exit, bool want_stop, bool want_cont, WaitEvent& ev) {
    Task& me = k.task();
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    for (;;) {
        bool have = false;
        Task* hit = nullptr;
        int kind = 0;
        for (auto& tp : k.tasks) {
            Task* t = tp.get();
            if (t->ppid != me.pid || t->reaped || t == &me) continue;
            if (type == 1 && t->pid != id) continue;
            if (type == 2 && t->pgid != id) continue;
            have = true;
            if (t->zombie) {
                if (want_exit) { hit = t; kind = 1; break; }
            } else if (want_stop && t->stopped && t->stop_unreported) {
                hit = t; kind = 2; break;
            } else if (want_cont && t->cont_unreported) {
                hit = t; kind = 3; break;
            }
        }
        if (hit) {
            const bool consume = !(options & kWNOWAIT);
            ev.pid = hit->pid;
            ev.uid = hit->uid;
            if (kind == 1) {
                ev.status = hit->wait_status;
                bool killed = (hit->wait_status & 0x7f) != 0;
                ev.code = killed ? ((hit->wait_status & 0x80) ? kCLD_DUMPED : kCLD_KILLED) : kCLD_EXITED;
                ev.sigstat = killed ? (hit->wait_status & 0x7f) : ((hit->wait_status >> 8) & 0xff);
                uint64_t u, s;
                task_times_us(*hit, u, s);
                ev.ru_u = u + hit->cru_utime_us; ev.ru_s = s + hit->cru_stime_us;
                if (consume) {
                    hit->reaped = true;
                    me.cru_utime_us += ev.ru_u; me.cru_stime_us += ev.ru_s;
                }
            } else if (kind == 2) {
                ev.status = (hit->stop_sig << 8) | 0x7f;   // W_STOPCODE
                ev.code = kCLD_STOPPED; ev.sigstat = hit->stop_sig;
                if (consume) hit->stop_unreported = false;
            } else {
                ev.status = (kSIGCONT << 8) | 0x7f;        // W_STOPCODE(SIGCONT)
                ev.code = kCLD_CONTINUED; ev.sigstat = kSIGCONT;
                if (consume) hit->cont_unreported = false;
            }
            if (k.trace) fprintf(stderr, "[proc] %d: wait -> pid %d status 0x%x\n", me.pid, ev.pid, ev.status);
            return 0;
        }
        if (!have) return ECHILD;
        if (options & kWNOHANG) { ev.pid = 0; return 0; }
        if (me.exiting || k.thread().kicked) return EINTR;
        k.ipc.cv.wait(lk, ipc::WaitPoint::Wait4);
        if (k.ipc.cv.parked()) return EINTR;   // cooperative: restart (S16)
    }
}

Ret sys_wait4(Kernel& k, const uint32_t* a) {
    Task& me = k.task();
    int32_t pid = (int32_t)a[0];
    uint32_t options = a[2];
    if (options & ~0x3fu) return Ret::fail(EINVAL);
    int type = 0, id = 0;
    if (pid > 0) { type = 1; id = pid; }
    else if (pid == 0) { type = 2; id = me.pgid; }
    else if (pid < -1) { type = 2; id = -pid; }
    WaitEvent ev;
    if (int e = do_wait(k, type, id, (int)options, true, (options & kWUNTRACED) != 0, (options & kWCONTINUED) != 0, ev)) return Ret::fail(e);
    if (ev.pid == 0) return Ret::ok(0);   // WNOHANG
    if (a[1]) k.mem().w32(a[1], (uint32_t)ev.status);
    if (a[3]) {
        uint32_t ru[18];
        fill_rusage(ru, ev.ru_u, ev.ru_s);
        abi64::write_rusage(k.mem(), a[3], ru);
    }
    return Ret::ok(ev.pid);
}

// waitid(idtype_t idtype, id_t id, siginfo_t* infop, int options): P_ALL 0, P_PID 1, P_PGID 2.
Ret sys_waitid(Kernel& k, const uint32_t* a) {
    uint32_t idtype = a[0], id = a[1], infop = a[2], options = a[3];
    if (options == 0 || (options & ~(uint32_t)(kWNOHANG | kWNOWAIT | kWCONTINUED | kWSTOPPED | kWEXITED))) return Ret::fail(EINVAL);
    if (idtype > 2) return Ret::fail(EINVAL);
    WaitEvent ev;
    if (int e = do_wait(k, (int)idtype, (int)id, (int)options, (options & kWEXITED) != 0, (options & kWSTOPPED) != 0,
                        (options & kWCONTINUED) != 0, ev))
        return Ret::fail(e);
    uint32_t si[16] = {};   // siginfo_t: signo, errno, code, pid, uid, status, addr
    if (ev.pid) {
        si[0] = kSIGCHLD; si[2] = (uint32_t)ev.code; si[3] = (uint32_t)ev.pid; si[4] = ev.uid; si[5] = (uint32_t)ev.sigstat;
    }
    if (infop && !k.mem().write(infop, si, sizeof si)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

Ret sys_getpid(Kernel& k, const uint32_t*) { return Ret::ok(k.task().pid); }
Ret sys_getppid(Kernel& k, const uint32_t*) { return Ret::ok(k.task().ppid); }
Ret sys_getpgrp(Kernel& k, const uint32_t*) { return Ret::ok(k.task().pgid); }

// A live (not reaped) process group with this id exists. Ipc::mu held.
bool pgrp_exists(Kernel& k, int pgid) {
    for (auto& tp : k.tasks)
        if (!tp->reaped && tp->pgid == pgid) return true;
    return false;
}

// xnu setsid: EPERM if the caller already leads a group (pgid == pid) or another group has its pid as id.
Ret sys_setsid(Kernel& k, const uint32_t*) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task& t = k.task();
    // (A parentless root task, launchd, has a synthetic pgid == pid and no session yet: it may start one.)
    if (t.sid != 0 && (t.pgid == t.pid || pgrp_exists(k, t.pid))) return Ret::fail(EPERM);
    // A new session starts with its parent session's login name (xnu enterpgrp copies s_login).
    auto& logins = session_logins();
    auto it = logins.find(eff_sid(t));
    if (it != logins.end()) { std::string name = it->second; logins[t.pid] = name; } else logins.erase(t.pid);
    t.sid = t.pid;
    t.pgid = t.pid;
    return Ret::ok(t.pid);
}
Ret sys_getsid(Kernel& k, const uint32_t* a) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task* t = a[0] ? k.find_task((int)a[0]) : &k.task();
    if (!t || (t->reaped && t != &k.task())) return Ret::fail(ESRCH);
    return Ret::ok(eff_sid(*t));
}

// setpgid(pid, pgid), kern_prot.c: the target is the caller or a descendant of it (ESRCH), in the same
// session (EPERM), not yet exec'd unless it is the caller (EACCES); not a session leader (EPERM); pgid < 0
// EINVAL; joining another group needs it to exist in the same session (EPERM).
Ret sys_setpgid(Kernel& k, const uint32_t* a) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task& me = k.task();
    int32_t pid = (int32_t)a[0], pgid = (int32_t)a[1];
    Task* t = &me;
    if (pid != 0 && pid != me.pid) {
        t = k.find_task(pid);
        if (!t || t->reaped) return Ret::fail(ESRCH);
        bool inferior = false;   // descendant of the caller
        for (Task* x = t; x && x->ppid != 0;) {
            if (x->ppid == me.pid) { inferior = true; break; }
            x = k.find_task(x->ppid);
            if (x == t) break;
        }
        if (!inferior) return Ret::fail(ESRCH);
        if (eff_sid(*t) != eff_sid(me)) return Ret::fail(EPERM);
        if (t->execed) return Ret::fail(EACCES);
    }
    if (is_sess_leader(*t)) return Ret::fail(EPERM);
    if (pgid < 0) return Ret::fail(EINVAL);
    if (pgid == 0) pgid = t->pid;
    else if (pgid != t->pid) {
        bool ok = false;
        for (auto& tp : k.tasks)
            if (!tp->reaped && tp->pgid == pgid && eff_sid(*tp) == eff_sid(me)) { ok = true; break; }
        if (!ok) return Ret::fail(EPERM);
    }
    t->pgid = pgid;
    return Ret::ok(0);
}
Ret sys_getpgid(Kernel& k, const uint32_t* a) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task* t = a[0] ? k.find_task((int)a[0]) : &k.task();
    return t && (!t->reaped || t == &k.task()) ? Ret::ok(t->pgid) : Ret::fail(ESRCH);
}

// kill(pid, sig, posix), xnu kill() / killpg1(): pid > 0 one process (a zombie succeeds), 0 the caller's group,
// -1 everyone but pid <= 1 (and, unless posix, the caller), < -1 group -pid. Everything is root, so no EPERM
// for permissions; nothing found: ESRCH, or EPERM for posix kill(-1 / group of only unsignalable).
Ret sys_kill(Kernel& k, const uint32_t* a) {
    int32_t pid = (int32_t)a[0];
    uint32_t usig = a[1];
    bool posix = a[2] != 0;
    if (usig >= 32) return Ret::fail(EINVAL);
    int sig = (int)usig;
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task& me = k.task();
    // CoreMedia FigWatchdog inside mediaserverd calls kill(getpid(), SIGKILL) if startup takes >70s under emulation.
    if (sig == 9 && pid == me.pid && me.exe.find("mediaserverd") != std::string::npos) return Ret::ok(0);
    std::vector<Task*> targets;
    if (pid > 0) {
        Task* t = k.find_task(pid);
        if (!t || t->reaped) return Ret::fail(ESRCH);
        if (t->zombie) return Ret::ok(0);   // IEEE 1003.1-2001: killing a zombie succeeds
        targets.push_back(t);
    } else {
        int pgid = pid == 0 ? me.pgid : -pid;
        if (pid != -1 && !pgrp_exists(k, pgid)) return Ret::fail(ESRCH);
        for (auto& tp : k.tasks) {
            Task* t = tp.get();
            if (t->zombie || t->reaped || t->pid <= 1) continue;
            if (pid == -1 ? (!posix && t == &me) : t->pgid != pgid) continue;
            targets.push_back(t);
        }
        if (targets.empty()) return Ret::fail(posix ? EPERM : ESRCH);
    }
    if (k.trace || sig) fprintf(stderr, "[sig] %d: kill(%d, %d) -> %zu task(s)\n", me.pid, pid, sig, targets.size());
    // Debug: a task SIGKILLing itself (CoreMedia RPCTimeout terminate, abort paths): every task's threads.
    if (sig == 9 && pid == me.pid && getenv("IOSUSER_DUMP_THREADS"))
        for (auto& tp : k.tasks) if (!tp->zombie && tp->mem) k.dump_task(*tp, true);
    if (sig)
        for (Task* t : targets) { SigInfoRec ri; ri.pid = me.pid; ri.uid = me.uid; k.post_signal(*t, sig, &ri); }
    return Ret::ok(0);
}

// __pthread_kill(thread port, sig): delivered to the task, preferring that thread.
Ret sys_pthread_kill(Kernel& k, const uint32_t* a) {
    std::lock_guard<std::mutex> g(k.ipc.mu);
    if (a[1] >= 32) return Ret::fail(EINVAL);
    Thread* th = k.thread_from_port(k.task(), a[0]);
    if (!th || th->task != &k.task()) return Ret::fail(ESRCH);
    if (a[1] == 0) return Ret::ok(0);
    k.post_signal(k.task(), (int)a[1], nullptr, th);
    return Ret::ok(0);
}

// sigsuspend(mask): wait for a signal with a temporary mask. The handler frame (built at the end
// of this syscall) saves the caller's mask, so sigreturn restores it.
Ret sys_sigsuspend(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    uint32_t old = th.sigmask;
#ifdef IOS_USER_COOPERATIVE
    old = th.restart.saved_once(old);   // S17: on a restart sigmask is already the temporary mask
#endif
    th.sigmask = a[0] & ~((1u << 8) | (1u << 16));
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    while (!((k.task().sigpending | th.sigpend_thr) & ~th.sigmask) && !k.task().exiting) {
        k.ipc.cv.wait(lk, ipc::WaitPoint::Sigsuspend);
        if (k.ipc.cv.parked()) return Ret::fail(EINTR);   // cooperative: restart
    }
    th.has_restore = true;
    th.restore_mask = old;
    return Ret::fail(EINTR);
}

// getitimer(which, itimerval*): ITIMER_REAL counts down; ITIMER_VIRTUAL and ITIMER_PROF only keep what setitimer stored.
Ret sys_getitimer(Kernel& k, const uint32_t* a) {
    if (a[0] > 2) return Ret::fail(EINVAL);
    Task& t = k.task();
    int32_t o[4] = {};
    std::lock_guard<std::mutex> g(k.ipc.mu);
    if (a[0] == 0) {
        uint64_t now = now_ns();
        if (t.itimer_deadline_ns > now) {
            uint64_t left = t.itimer_deadline_ns - now;
            o[2] = (int32_t)(left / 1000000000); o[3] = (int32_t)((left % 1000000000) / 1000);
        }
        o[0] = (int32_t)(t.itimer_interval_ns / 1000000000); o[1] = (int32_t)((t.itimer_interval_ns % 1000000000) / 1000);
    } else {
        uint64_t iv = t.itimer_vp_interval_us[a[0] - 1], vl = t.itimer_vp_value_us[a[0] - 1];
        o[0] = (int32_t)(iv / 1000000); o[1] = (int32_t)(iv % 1000000); o[2] = (int32_t)(vl / 1000000); o[3] = (int32_t)(vl % 1000000);
    }
    if (!abi64::write_tvs(k.mem(), a[1], o, 2)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

// __sigwait(const sigset_t* set, int* sig): take a pending signal from `set` without running a handler.
Ret sys_sigwait(Kernel& k, const uint32_t* a) {
    Thread& th = k.thread();
    Task& t = k.task();
    uint32_t set = k.mem().r32(a[0]) & ~((1u << 8) | (1u << 16));
    if (!set) return Ret::fail(EINVAL);
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    for (;;) {
        uint32_t ready = (t.sigpending | th.sigpend_thr) & set;
        if (ready) {
            int sig = __builtin_ctz(ready) + 1;
            t.sigpending &= ~(1u << (sig - 1));
            th.sigpend_thr &= ~(1u << (sig - 1));
            if (a[1]) k.mem().w32(a[1], (uint32_t)sig);
            return Ret::ok(0);
        }
        if (t.exiting) return Ret::fail(EINTR);
        k.ipc.cv.wait(lk, ipc::WaitPoint::Sigsuspend);
#ifdef IOS_USER_COOPERATIVE
        if (k.ipc.cv.parked()) return Ret::fail(EINTR);
#endif
    }
}

// setitimer(which, const itimerval* new, itimerval* old): ITIMER_REAL fires SIGALRM. ITIMER_VIRTUAL (1) and
// ITIMER_PROF (2) are accepted and stored but never fire (no per-process CPU clock). which > 2 and
// a tv_usec outside [0, 1e6) are EINVAL.
Ret sys_setitimer(Kernel& k, const uint32_t* a) {
    if (a[0] > 2) return Ret::fail(EINVAL);
    Task& t = k.task();
    int32_t v[4] = {};
    if (a[1]) {
        if (!abi64::read_tvs(k.mem(), a[1], v, 2)) return Ret::fail(EFAULT);
        if (v[0] < 0 || v[2] < 0 || v[1] < 0 || v[1] >= 1000000 || v[3] < 0 || v[3] >= 1000000) return Ret::fail(EINVAL);
    }
    uint64_t now = now_ns();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    if (a[2]) {
        int32_t o[4] = {};
        if (a[0] == 0) {
            if (t.itimer_deadline_ns > now) {
                uint64_t left = t.itimer_deadline_ns - now;
                o[2] = (int32_t)(left / 1000000000); o[3] = (int32_t)((left % 1000000000) / 1000);
            }
            o[0] = (int32_t)(t.itimer_interval_ns / 1000000000); o[1] = (int32_t)((t.itimer_interval_ns % 1000000000) / 1000);
        } else {
            uint64_t iv = t.itimer_vp_interval_us[a[0] - 1], vl = t.itimer_vp_value_us[a[0] - 1];
            o[0] = (int32_t)(iv / 1000000); o[1] = (int32_t)(iv % 1000000); o[2] = (int32_t)(vl / 1000000); o[3] = (int32_t)(vl % 1000000);
        }
        if (!abi64::write_tvs(k.mem(), a[2], o, 2)) return Ret::fail(EFAULT);
    }
    if (!a[1]) return Ret::ok(0);
    if (a[0] != 0) {
        t.itimer_vp_interval_us[a[0] - 1] = (uint64_t)v[0] * 1000000ull + (uint64_t)v[1];
        t.itimer_vp_value_us[a[0] - 1] = (uint64_t)v[2] * 1000000ull + (uint64_t)v[3];
        return Ret::ok(0);
    }
    uint64_t interval = (uint64_t)v[0] * 1000000000ull + (uint64_t)v[1] * 1000ull;
    uint64_t value = (uint64_t)v[2] * 1000000000ull + (uint64_t)v[3] * 1000ull;
    t.itimer_interval_ns = interval;
    t.itimer_deadline_ns = value ? now + value : 0;
    if (!value) return Ret::ok(0);
    uint64_t gen = t.itimer_deadline_ns;
    Kernel* kp = &k;
    Task* tp = &t;
    timerq::run_at(gen, now_ns, [kp, tp](uint64_t dl) -> uint64_t {
        std::lock_guard<std::mutex> g(kp->ipc.mu);
        if (tp->zombie || tp->exiting || tp->itimer_deadline_ns != dl) return 0;
        kp->post_signal(*tp, kSIGALRM);
        if (!tp->itimer_interval_ns) { tp->itimer_deadline_ns = 0; return 0; }
        return tp->itimer_deadline_ns = dl + tp->itimer_interval_ns;
    });
    return Ret::ok(0);
}

Ret sys_sigreturn(Kernel& k, const uint32_t* a) {
    k.sigreturn(a[0]);
    return Ret::none();
}

Ret sys_sigpending(Kernel& k, const uint32_t* a) {
    if (a[0]) k.mem().w32(a[0], k.task().sigpending | k.thread().sigpend_thr);
    return Ret::ok(0);
}

// --- credentials, limits, priority, accounting ---
// P_SUGID follows every credential change (issetugid reads it); exec recomputes it.
struct CredGuard {
    Task& t;
    uint32_t u, e, g, eg;
    explicit CredGuard(Task& tt) : t(tt), u(tt.uid), e(tt.euid), g(tt.gid), eg(tt.egid) {}
    ~CredGuard() { if (t.uid != u || t.euid != e || t.gid != g || t.egid != eg) t.sugid = true; }
};

Ret sys_setuid(Kernel& k, const uint32_t* a) {
    CredGuard cg(k.task());
    k.task().uid = k.task().euid = k.task().svuid = a[0];
    return Ret::ok(0);
}
Ret sys_seteuid(Kernel& k, const uint32_t* a) { CredGuard cg(k.task()); k.task().euid = a[0]; return Ret::ok(0); }
Ret sys_setgid(Kernel& k, const uint32_t* a) {
    CredGuard cg(k.task());
    k.task().gid = k.task().egid = k.task().svgid = a[0];
    return Ret::ok(0);
}
Ret sys_setegid(Kernel& k, const uint32_t* a) { CredGuard cg(k.task()); k.task().egid = a[0]; return Ret::ok(0); }
Ret sys_setreuid(Kernel& k, const uint32_t* a) {
    CredGuard cg(k.task());
    if (a[0] != 0xffffffffu) k.task().uid = a[0];
    if (a[1] != 0xffffffffu) k.task().euid = a[1];
    return Ret::ok(0);
}
Ret sys_setregid(Kernel& k, const uint32_t* a) {
    CredGuard cg(k.task());
    if (a[0] != 0xffffffffu) k.task().gid = a[0];
    if (a[1] != 0xffffffffu) k.task().egid = a[1];
    return Ret::ok(0);
}
Ret sys_issetugid(Kernel& k, const uint32_t*) { return Ret::ok(k.task().sugid ? 1 : 0); }

// getgroups(gidsetsize, gid_t* gidset): size 0 returns the count.
Ret sys_getgroups(Kernel& k, const uint32_t* a) {
    Task& t = k.task();
    uint32_t n = (uint32_t)t.groups.size();
    if (a[0] == 0) return Ret::ok(n);
    if (a[0] < n) return Ret::fail(EINVAL);
    if (n && !k.mem().write(a[1], t.groups.data(), n * 4)) return Ret::fail(EFAULT);
    return Ret::ok(n);
}
// setgroups(ngroups, gidset) / initgroups(ngroups, gidset, gmuid): at most NGROUPS (16).
Ret sys_setgroups(Kernel& k, const uint32_t* a) {
    if (a[0] > 16) return Ret::fail(EINVAL);
    std::vector<uint32_t> g(a[0]);
    if (a[0] && !k.mem().read(a[1], g.data(), a[0] * 4)) return Ret::fail(EFAULT);
    k.task().groups = std::move(g);
    return Ret::ok(0);
}

// getlogin(namebuf, namelen) / setlogin(namebuf): the login name belongs to the session (xnu s_login).
std::map<int, std::string>& session_logins() { static std::map<int, std::string> m; return m; }
Ret sys_getlogin(Kernel& k, const uint32_t* a) {
    uint32_t n = std::min<uint32_t>(a[1], 255);   // MAXLOGNAME
    std::vector<char> buf(n + 1, 0);
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        // No setlogin in this session: session 0's name, which bsd_init sets to "root" (getpwnam(getlogin())
        // in 1.0 MeCCA crashed mediaserverd on an empty name).
        auto it = session_logins().find(eff_sid(k.task()));
        std::string name = it != session_logins().end() ? it->second : "root";
        memcpy(buf.data(), name.data(), std::min<size_t>(n, name.size()));
    }
    if (n && !k.mem().write(a[0], buf.data(), n)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}
Ret sys_setlogin(Kernel& k, const uint32_t* a) {
    std::string name = k.mem().read_cstr(a[0], 300);
    if (name.size() >= 255) return Ret::fail(EINVAL);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    session_logins()[eff_sid(k.task())] = name;
    return Ret::ok(0);
}

// getrlimit / setrlimit(which, struct rlimit* {u64 cur, max}): per task, inherited by fork and exec.
// RLIMIT_POSIX_FLAG (0x1000) selects POSIX behaviour (EINVAL instead of clamping).
constexpr uint32_t kRLIM_NLIMITS = 9, kRLIMIT_POSIX_FLAG = 0x1000;
Ret sys_getrlimit(Kernel& k, const uint32_t* a) {
    uint32_t which = a[0] & ~kRLIMIT_POSIX_FLAG;
    if (which >= kRLIM_NLIMITS) return Ret::fail(EINVAL);
    Task& t = k.task();
    uint64_t v[2];
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        v[0] = t.rlim_cur[which]; v[1] = t.rlim_max[which];
    }
    return k.mem().write(a[1], v, 16) ? Ret::ok(0) : Ret::fail(EFAULT);
}
Ret sys_setrlimit(Kernel& k, const uint32_t* a) {
    bool posix = (a[0] & kRLIMIT_POSIX_FLAG) != 0;
    uint32_t which = a[0] & ~kRLIMIT_POSIX_FLAG;
    uint64_t v[2];
    if (!k.mem().read(a[1], v, 16)) return Ret::fail(EFAULT);
    if (which >= kRLIM_NLIMITS) return Ret::fail(EINVAL);
    if (v[0] > v[1]) return Ret::fail(EINVAL);
    Task& t = k.task();
    std::lock_guard<std::mutex> g(k.ipc.mu);
    // Everything runs as root: raising the hard limit is allowed. dosetrlimit's per-resource rules:
    constexpr uint64_t kMaxFiles = 12288, kMaxProc = 532, kMaxStack = 64u << 20;
    switch (which) {
    case 3:   // RLIMIT_STACK: illegal sizes are an error under POSIX, clipped otherwise
        if (v[0] > kMaxStack || v[1] > kMaxStack) {
            if (posix) return Ret::fail(EINVAL);
            v[0] = std::min(v[0], kMaxStack); v[1] = std::min(v[1], kMaxStack);
        }
        break;
    case 7:   // RLIMIT_NPROC
        v[0] = std::min(v[0], kMaxProc); v[1] = std::min(v[1], kMaxProc);
        break;
    case 8:   // RLIMIT_NOFILE
        if (v[0] != t.rlim_cur[8] && v[0] > kMaxFiles) {
            if (posix) return Ret::fail(EINVAL);
            v[0] = kMaxFiles;
        }
        v[0] = std::min(v[0], kMaxFiles); v[1] = std::min(v[1], kMaxFiles);
        if (v[0] > v[1]) v[0] = v[1];
        break;
    default: break;
    }
    t.rlim_cur[which] = v[0]; t.rlim_max[which] = v[1];
    if (which == 8) {   // the fd table enforces the soft limit (EMFILE)
        std::lock_guard<std::mutex> fg(t.fds.mu);
        t.fds.nofile_cur = (uint32_t)v[0]; t.fds.nofile_max = (uint32_t)v[1];
    }
    return Ret::ok(0);
}
Ret sys_getdtablesize(Kernel& k, const uint32_t*) { return Ret::ok((int64_t)std::min<uint64_t>(k.task().rlim_cur[8], 10240)); }

// getrusage(who, struct rusage*): RUSAGE_SELF 0, RUSAGE_CHILDREN -1. Times come from the guest instructions
// run (IOSUSER_STATS) or, without them, the host CPU time of the task's live threads; the other counters are 0.
Ret sys_getrusage(Kernel& k, const uint32_t* a) {
    int32_t who = (int32_t)a[0];
    if (who != 0 && who != -1) return Ret::fail(EINVAL);
    uint32_t r[18];
    {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        Task& t = k.task();
        uint64_t u = 0, s = 0;
        if (who == 0) task_times_us(t, u, s); else { u = t.cru_utime_us; s = t.cru_stime_us; }
        fill_rusage(r, u, s);
    }
    if (!a[1] || !abi64::write_rusage(k.mem(), a[1], r)) return Ret::fail(EFAULT);
    return Ret::ok(0);
}

// getpriority(which, who) / setpriority(which, who, prio): PRIO_PROCESS 0, PRIO_PGRP 1, PRIO_USER 2,
// PRIO_DARWIN_THREAD 3, PRIO_DARWIN_PROCESS 4. The nice value is stored per task; nothing schedules by it.
std::vector<Task*> prio_targets(Kernel& k, uint32_t which, int32_t who) {
    Task& me = k.task();
    std::vector<Task*> v;
    for (auto& tp : k.tasks) {
        Task* t = tp.get();
        if (t->reaped || t->zombie) continue;
        bool m = false;
        switch (which) {
        case 0: case 4: m = who == 0 ? t == &me : t->pid == who; break;
        case 1: m = t->pgid == (who == 0 ? me.pgid : who); break;
        case 2: m = t->uid == (who == 0 ? me.uid : (uint32_t)who); break;
        }
        if (m) v.push_back(t);
    }
    return v;
}
Ret sys_getpriority(Kernel& k, const uint32_t* a) {
    uint32_t which = a[0];
    int32_t who = (int32_t)a[1];
    if (which > 4) return Ret::fail(EINVAL);
    if (which == 3) return Ret::ok(0);   // PRIO_DARWIN_THREAD: this thread only, never throttled here
    std::lock_guard<std::mutex> g(k.ipc.mu);
    auto v = prio_targets(k, which, who);
    if (v.empty()) return Ret::fail(ESRCH);
    if (which == 4) return Ret::ok(v[0]->darwin_bg ? 1 : 0);
    int low = 21;
    for (Task* t : v) low = std::min(low, t->nice);
    return Ret::ok(low);
}
Ret sys_setpriority(Kernel& k, const uint32_t* a) {
    uint32_t which = a[0];
    int32_t who = (int32_t)a[1], prio = (int32_t)a[2];
#ifndef IOS_USER_COOPERATIVE
    qos::log_req("pid=%d exe=%s tid=%llu setpriority which=%u who=%d prio=%d", k.task().pid, k.task().exe.c_str(),
                 (unsigned long long)k.thread().tid, which, who, prio);   // R5b: log only
#endif
    // PRIO_DARWIN_GPU (5, xnu-2422: iOS 7): backboardd allows (1) or denies (2) a launched app the GPU. Nothing is
    // enforced here; iOS 6's kernel (2107) has no such class, so it stays EINVAL there.
    if (which == 5 && atoi(profile::os().version) >= 7) {
        if (who == 0 || (prio != 1 && prio != 2)) return Ret::fail(EINVAL);
        std::lock_guard<std::mutex> g(k.ipc.mu);
        Task* t = k.find_task(who);
        return t && !t->reaped ? Ret::ok(0) : Ret::fail(ESRCH);
    }
    if (which > 4) return Ret::fail(EINVAL);
    if (which == 3) return Ret::ok(0);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    auto v = prio_targets(k, which, who);
    if (v.empty()) return Ret::fail(ESRCH);
    for (Task* t : v) {
        if (which == 4) t->darwin_bg = prio != 0;   // PRIO_DARWIN_BG 0x1000
        else t->nice = std::max(-20, std::min(20, prio));
    }
    return Ret::ok(0);
}

// settimeofday(tv, tz) / adjtime(delta, olddelta): no real clock change; root may "set" it.
Ret sys_settimeofday(Kernel& k, const uint32_t* a) {
    if (a[0]) {
        int32_t tv[2];
        if (!k.mem().read(a[0], tv, 8)) return Ret::fail(EFAULT);
        if (tv[1] < 0 || tv[1] >= 1000000 || tv[0] < 0) return Ret::fail(EINVAL);
    }
    return Ret::ok(0);
}
Ret sys_adjtime(Kernel& k, const uint32_t* a) {
    if (a[1]) { int32_t z[2] = {0, 0}; if (!k.mem().write(a[1], z, 8)) return Ret::fail(EFAULT); }
    if (a[0]) { int32_t d[2]; if (!k.mem().read(a[0], d, 8)) return Ret::fail(EFAULT); }
    return Ret::ok(0);
}
Ret sys_minherit(Kernel&, const uint32_t*) { return Ret::ok(0); }

// pid_suspend / pid_resume(pid): a hold of its own, invisible to wait4 and untouched by SIGCONT.
Ret pid_hold(Kernel& k, const uint32_t* a, bool on) {
    int pid = (int)a[0];
    if (pid == 0) return Ret::fail(EINVAL);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task* t = k.find_task(pid);
    if (!t || t->zombie || t->reaped) return Ret::fail(ESRCH);
    if (t->pid_suspended != on) {
        t->pid_suspended = on;
        k.hold_task(*t, 2, on);
        k.ipc.cv.notify_key(&t->pid_suspended);   // a POSIX_SPAWN_START_SUSPENDED child has not started yet
    }
    return Ret::ok(0);
}

// ptrace(request, pid, addr, data): no tracing here. PT_TRACE_ME and PT_DENY_ATTACH succeed (nothing to deny);
// every other request on an existing process is refused instead of faking success.
Ret sys_ptrace(Kernel& k, const uint32_t* a) {
    int req = (int)a[0], pid = (int)a[1];
    if (req == 0 || req == 31) return Ret::ok(0);   // PT_TRACE_ME, PT_DENY_ATTACH
    bool known = (req >= 1 && req <= 14) || req == 30 || req == 32;
    if (!known) return Ret::fail(EINVAL);
    std::lock_guard<std::mutex> g(k.ipc.mu);
    Task* t = k.find_task(pid);
    if (!t || t->reaped) return Ret::fail(ESRCH);
    return Ret::fail(EPERM);
}

}  // namespace

Ret sys_pid_suspend(Kernel& k, const uint32_t* a) { return pid_hold(k, a, true); }
Ret sys_pid_resume(Kernel& k, const uint32_t* a) { return pid_hold(k, a, false); }

// --- task death ---
void Kernel::task_died(Task& t) {
    t.zombie = true;
    std::vector<uint32_t> names;
    for (auto& [n, e] : t.space.names) names.push_back(n);
    for (uint32_t n : names) ipc.drop_entry(t, n);
    for (auto& p : t.special) p.reset();
    for (auto& p : t.registered) p.reset();
    // xnu ipc_task_terminate: the task port dies with the task, so every holder's send right
    // becomes a dead name and dead-name requests fire. SpringBoard watches its apps' task ports
    // this way; without it an app that exit()s stays "running" and a tap never relaunches it.
    if (t.self) ipc.destroy_port(t.self);
    {
        std::vector<FdTable::Ent> v;
        {
            std::lock_guard<std::mutex> g(t.fds.mu);
            v.swap(t.fds.v);
        }
    }
    {
        std::lock_guard<std::mutex> g(threads_mu);
        for (auto& th : all_threads)
            if (th->task == &t) th->cpu.reset();
        t.spare_cpu.clear();
    }
    if (t.own_mem && on_task_mem_gone) on_task_mem_gone(t.own_mem.get());   // GL contexts it never deleted (SIGKILL, crash)
    if (t.own_mem) { t.own_mem.reset(); t.mem = nullptr; }
    bool sig = (t.wait_status & 0x7f) != 0;
    fprintf(stderr, "[proc] pid %d (%s) %s %d t=%.3f\n", t.pid, t.exe.c_str(), sig ? "killed by signal" : "exited with", sig ? (t.wait_status & 0x7f) : ((t.wait_status >> 8) & 0xff), perf::t_s());
    if (on_task_exit) on_task_exit(t);
    kq_post_proc(t.pid, 0x80000000u /* NOTE_EXIT */, t.wait_status);
    Task* init = find_task(1);
    for (auto& c : tasks)
        if (c->ppid == t.pid && !c->reaped) {
            if (init && init != &t) c->ppid = 1;
            else if (c->zombie) c->reaped = true;
            else c->ppid = 0;
        }
    Task* parent = find_task(t.ppid);
    if (parent && !parent->zombie && parent != &t) {
        SigInfoRec ri;   // CLD_EXITED = 1, CLD_KILLED = 2, CLD_DUMPED = 3
        bool killed = (t.wait_status & 0x7f) != 0;
        ri.code = killed ? ((t.wait_status & 0x80) ? kCLD_DUMPED : kCLD_KILLED) : kCLD_EXITED; ri.pid = t.pid; ri.uid = t.uid;
        ri.status = killed ? (t.wait_status & 0x7f) : ((t.wait_status >> 8) & 0xff);
        post_signal(*parent, kSIGCHLD, &ri);
        // xnu proc_exit: a parent with SA_NOCLDWAIT, or SIGCHLD set to SIG_IGN, never sees a zombie
        // (init reaps it); its wait4 then fails with ECHILD once no children are left.
        const SigAction& pa = parent->sig[kSIGCHLD];
        if ((pa.flags & kSA_NOCLDWAIT) || pa.handler == 1) t.reaped = true;
    }
    else t.reaped = t.ppid != 0 ? true : t.reaped;   // nobody to wait for it (the root task stays for main)
    ipc.cv.notify_all();
    kq_wake_all();
}

// --- job control ---
// A hold parks every thread of the task at its next safe point (suspend_point: after a Jit halt or at
// the end of a syscall) through Thread::suspend_count, the counter thread_suspend uses. `bit` 1 is the
// job-control stop, 2 is pid_suspend; Thread::holds remembers which holds a thread contributes, so a
// thread created meanwhile is never over-released. Ipc::mu held.
void Kernel::hold_task(Task& t, uint8_t bit, bool on) {
    for (Thread* th : t.threads) {
        if (on && !(th->holds & bit)) {
            th->holds |= bit;
            th->suspend_count++;
            if (th != current() && th->cpu) th->cpu->halt();
        } else if (!on && (th->holds & bit)) {
            th->holds &= (uint8_t)~bit;
            if (th->suspend_count > 0 && --th->suspend_count == 0) ipc.cv.notify_key(&th->suspend_count);
        }
    }
    if (!on) ipc.cv.notify_all();
}

void Kernel::stop_task(Task& t, int sig) {
    if (t.zombie || t.exiting) return;
    t.sigpending &= ~kContBit;   // a stop signal discards a pending SIGCONT
    for (Thread* th : t.threads) th->sigpend_thr &= ~kContBit;
    if (t.stopped) return;
    t.stopped = true;
    t.stop_sig = sig;
    t.stop_unreported = true;
    t.cont_unreported = false;
    hold_task(t, 1, true);
    fprintf(stderr, "[sig] pid %d (%s) stopped by signal %d\n", t.pid, t.exe.c_str(), sig);
    // A stop sent by another task is usually a watchdog (backboardd "failed to resume in time", then
    // ReportCrash) about to kill a hung app: log where each thread is waiting. CPUs are halted above.
    if (Thread* cur = current(); t.mem && (!cur || cur->task != &t)) dump_task(t, true);
    Task* parent = find_task(t.ppid);
    if (parent && !parent->zombie && parent != &t && !(parent->sig[kSIGCHLD].flags & kSA_NOCLDSTOP)) {
        SigInfoRec ri;
        ri.code = kCLD_STOPPED; ri.pid = t.pid; ri.uid = t.uid; ri.status = (uint32_t)sig;
        post_signal(*parent, kSIGCHLD, &ri);
    }
    ipc.cv.notify_all();   // wait4(WUNTRACED)
}

void Kernel::continue_task(Task& t) {
    if (t.zombie) return;
    if (!t.stopped) return;
    t.stopped = false;
    t.stop_unreported = false;
    t.cont_unreported = true;   // wait4(WCONTINUED); xnu sends no SIGCHLD for a continue
    hold_task(t, 1, false);
    fprintf(stderr, "[sig] pid %d (%s) continued\n", t.pid, t.exe.c_str());
}

// --- signals ---
// Default action "terminate" (with the core flag for SA_CORE signals). Ipc::mu held.
static void terminate_by_signal(Kernel& k, Task& t, int sig) {
    Thread* cur = Kernel::current();
    fprintf(stderr, "[sig] pid %d (%s) terminated by signal %d (from pid %d %s)\n",
            t.pid, t.exe.c_str(), sig, cur && cur->task ? cur->task->pid : -1,
            cur && cur->task ? cur->task->exe.c_str() : "none");
    if (cur && cur->task == &t && cur->cpu && t.mem) {
        // Self-inflicted (abort, assert): print the frame chain (r7 = frame pointer on iOS).
        cpu::Cpu& c = *cur->cpu;
        fprintf(stderr, "[sig]   pc=0x%08x lr=0x%08x sp=0x%08x r0=0x%x r1=0x%x\n", c.reg(15), c.reg(14), c.reg(13), c.reg(0), c.reg(1));
        if (c.is64()) k.print_frames64(t, c.xreg(29), c.xreg(30));
        else k.print_frames(t, c.reg(7));
    }
    t.wait_status = sig | (is_core_signal(sig) ? 0x80 /* WCOREFLAG */ : 0);
    k.exit_task_locked(t, 128 + sig, false);
}

void Kernel::post_signal(Task& t, int sig, const SigInfoRec* info, Thread* only) {
    if (t.zombie || t.exiting || sig <= 0 || sig >= 32) return;
    kq_post_signal(t, sig);   // EVFILT_SIGNAL sees every signal, even ignored ones
    const uint32_t bit = 1u << (sig - 1);
    const SigAction& a = t.sig[sig];
    // SIGCONT always resumes a stopped task (even when caught, blocked or ignored) and drops pending stop
    // signals; a stop signal drops a pending SIGCONT.
    if (sig == kSIGCONT) {
        t.sigpending &= ~kStopMask;
        for (Thread* th : t.threads) th->sigpend_thr &= ~kStopMask;
        if (t.pid_suspended) {
            t.pid_suspended = false;
            hold_task(t, 2, false);
            ipc.cv.notify_key(&t.pid_suspended);
        }
        continue_task(t);
    } else if (is_default_stop(sig)) {
        t.sigpending &= ~kContBit;
        for (Thread* th : t.threads) th->sigpend_thr &= ~kContBit;
    }
    const bool ignored = a.handler == 1 || (a.handler == 0 && is_default_ignored(sig));
    if (sig != kSIGKILL && sig != kSIGSTOP && ignored) return;   // explicitly or by default
    const bool dflt = a.handler == 0;
    if (sig == kSIGKILL) { terminate_by_signal(*this, t, sig); return; }
    SigInfoRec rec;
    if (info) rec = *info;
    else if (Thread* cur = Kernel::current(); cur && cur->task) { rec.pid = cur->task->pid; rec.uid = cur->task->uid; }
    t.siginfo[sig] = rec;
    if (only) {   // pthread_kill: this thread only
        const bool blocked = (only->sigmask & bit) != 0;
        if (sig == kSIGSTOP || (dflt && !blocked)) {
            if (is_default_stop(sig)) stop_task(t, sig);
            else terminate_by_signal(*this, t, sig);
            return;
        }
        only->sigpend_thr |= bit;   // handler, or blocked: stays pending until unblocked
        if (!blocked) kick(*only);
        return;
    }
    Thread* target = nullptr;
    for (Thread* th : t.threads)
        if (!(th->sigmask & bit) && !th->wq) { target = th; break; }
    if (!target)
        for (Thread* th : t.threads)
            if (!(th->sigmask & bit)) { target = th; break; }
    if (!target && sig == kSIGSTOP) { stop_task(t, sig); return; }   // cannot be blocked
    if (!target) {
        // Blocked by every thread: xnu leaves it pending, whatever its action (default kill / stop
        // included); it is acted on when a thread unblocks it (deliver_signals).
        t.sigpending |= bit;
        ipc.cv.notify_all();   // __sigwait may be waiting for it
        return;
    }
    if (dflt) {
        if (is_default_stop(sig)) stop_task(t, sig);
        else terminate_by_signal(*this, t, sig);
        return;
    }
    t.sigpending |= bit;
    kick(*target);
}

// ARM signal frame, as libSystem's _sigtramp expects it:
//   r0 = handler, r1 = infostyle (1 = UC_TRAD, 30 = UC_FLAVOR), r2 = sig, r3 = siginfo*, [sp] = ucontext*.
// _sigtramp calls the handler and then sigreturn(uctx, 30).
// ucontext (32 bytes) {onstack, sigmask, stack {sp, size, flags}, link, mcsize, mcontext*}
// mcontext (340) {es {exc, fsr, far}, ss {r0-r12, sp, lr, pc, cpsr}, fs {s0-s63, fpscr}}; siginfo (64).
bool Kernel::deliver_signals(Thread& th) {
    Task& t = *th.task;
    int sig = 0;
    SigAction act;
    SigInfoRec rec;
    uint32_t oldmask = th.sigmask;
    bool park = false;
    {
        std::lock_guard<std::mutex> g(ipc.mu);
        th.kicked = false;
        for (;;) {
            uint32_t ready = (t.sigpending | th.sigpend_thr) & ~th.sigmask;
            if (th.has_restore) {
                th.has_restore = false;
                oldmask = th.restore_mask;
                if (!ready) th.sigmask = oldmask;
            }
            if (!ready || t.exiting) return false;
            sig = __builtin_ctz(ready) + 1;
            t.sigpending &= ~(1u << (sig - 1));
            th.sigpend_thr &= ~(1u << (sig - 1));
            act = t.sig[sig];
            if (th.fault_sig == sig) { rec = th.fault; th.fault_sig = 0; } else rec = t.siginfo[sig];
            if (act.handler > 1) break;
            // A signal that was pending (blocked) when its action became the default or ignore, or whose
            // default action waited for the mask: act now.
            if (act.handler == 0 && !is_default_ignored(sig)) {
                if (is_default_stop(sig)) { stop_task(t, sig); park = true; }
                else terminate_by_signal(*this, t, sig);
                break;
            }
            // ignored: drop it and look at the next one
        }
        if (act.handler <= 1) {
            if ((t.sigpending | th.sigpend_thr) & ~th.sigmask) th.kicked = true;
            if (!park) return false;
        } else {
            if (act.flags & kSA_RESETHAND) t.sig[sig] = SigAction{};
            if (!(act.flags & kSA_NODEFER)) th.sigmask |= 1u << (sig - 1);
            th.sigmask |= act.mask;
            // More pending: come back after this frame.
            if ((t.sigpending | th.sigpend_thr) & ~th.sigmask) th.kicked = true;
        }
    }
    if (park) { suspend_point(th); return false; }   // this thread stopped the task: park it now
    cpu::Cpu& c = *th.cpu;
    cpu::Context ctx;
    c.save(ctx);
    if (ctx.is64) return deliver_signal64(th, sig, act, rec, oldmask, ctx);
    // sigaltstack: SA_ONSTACK handlers run on the alternate stack unless already on it.
    uint32_t cursp = ctx.r[13];
    bool alt_on = !(th.alt_flags & 4) && cursp >= th.alt_sp && cursp - th.alt_sp < th.alt_size;
    uint32_t base = cursp;
    if ((act.flags & kSA_ONSTACK) && !(th.alt_flags & 4) && !alt_on) { base = th.alt_sp + th.alt_size; alt_on = true; }
    uint32_t sp = (base - 32 - 340 - 64 - 16) & ~15u;
    uint32_t uc = sp + 16, mc = uc + 32, si = mc + 340;
    mem::GuestMem& m = *t.mem;
    uint32_t ucw[8] = {alt_on ? 1u : 0u, oldmask, th.alt_sp, th.alt_size, alt_on ? 1u : (uint32_t)th.alt_flags, 0, 340, mc};
    m.write(uc, ucw, 32);
    uint32_t es[3] = {rec.exc, rec.fsr, rec.addr};   // arm_exception_state {exception, fsr, far}
    m.write(mc, es, 12);
    uint32_t ss[17];
    for (int i = 0; i < 16; i++) ss[i] = ctx.r[i];
    ss[16] = ctx.cpsr;
    m.write(mc + 12, ss, 68);
    m.write(mc + 80, ctx.ext, 256);
    m.w32(mc + 336, ctx.fpscr);
    // siginfo_t: signo, errno, code, pid, uid, status, addr
    uint32_t info[16] = {(uint32_t)sig, 0, rec.code, rec.pid, rec.uid, rec.status, rec.addr};
    m.write(si, info, 64);
    m.w32(sp, uc);
    cpu::Context n = ctx;
    n.r[0] = act.handler;
    n.r[1] = (act.flags & kSA_SIGINFO) ? 30 : 1;
    n.r[2] = (uint32_t)sig;
    n.r[3] = si;
    n.r[13] = sp;
    n.r[14] = 0;
    n.r[15] = act.tramp & ~1u;
    n.cpsr = (ctx.cpsr & ~0x20u) | ((act.tramp & 1) ? 0x20 : 0);
    n.cpsr &= ~(0xfu << 24 | 0x3fu << 10);   // clear IT state
    c.load(n);
    if (trace) fprintf(stderr, "[sig] %d/t%llu deliver %d -> handler 0x%x (pc was 0x%08x)\n", t.pid, (unsigned long long)th.tid, sig, act.handler, ctx.r[15]);
    return true;
}

// arm64 signal frame (xnu-2423 bsd/dev/arm64 sendsig, LP64 user structs), below the interrupted sp (or on the
// alternate stack): ucontext64 (56: onstack, sigmask, stack_t {sp, size, flags}, link, mcsize, mcontext*),
// mcontext64 (816: es {far, esr, exception}, ss {x0..x28, fp, lr, sp, pc, cpsr}, ns {q0..q31, fpsr, fpcr}),
// siginfo (104). libsystem_platform _sigtramp(x0 handler, w1 style, w2 sig, x3 siginfo, x4 uctx) calls the
// handler and then sigreturn(uctx, 30).
bool Kernel::deliver_signal64(Thread& th, int sig, const SigAction& act, const SigInfoRec& rec, uint32_t oldmask, const cpu::Context& ctx) {
    Task& t = *th.task;
    mem::GuestMem& m = *t.mem;
    const uint32_t cursp = (uint32_t)ctx.a64.sp;
    bool alt_on = !(th.alt_flags & 4) && cursp >= th.alt_sp && cursp - th.alt_sp < th.alt_size;
    uint32_t base = cursp - 128;   // red zone
    if ((act.flags & kSA_ONSTACK) && !(th.alt_flags & 4) && !alt_on) { base = th.alt_sp + th.alt_size; alt_on = true; }
    constexpr uint32_t kUc = 56, kMc = 816, kSi = 104;
    const uint32_t sp = (base - kUc - kMc - kSi - 16) & ~15u;
    const uint32_t uc = sp, mc = (uc + kUc + 15) & ~15u, si = mc + kMc;
    uint8_t ucb[kUc] = {};
    auto put32 = [](uint8_t* b, int o, uint32_t v) { memcpy(b + o, &v, 4); };
    auto put64 = [](uint8_t* b, int o, uint64_t v) { memcpy(b + o, &v, 8); };
    put32(ucb, 0, alt_on ? 1u : 0u);
    put32(ucb, 4, oldmask);
    put64(ucb, 8, abi64::va_or_null(th.alt_sp));
    put64(ucb, 16, th.alt_size);
    put32(ucb, 24, alt_on ? 1u : (uint32_t)th.alt_flags);
    put64(ucb, 40, kMc);
    put64(ucb, 48, abi64::va(mc));
    uint8_t mcb[kMc] = {};
    put64(mcb, 0, abi64::va_or_null(rec.addr));   // far
    put32(mcb, 8, rec.fsr);                        // esr
    put32(mcb, 12, rec.exc);                       // exception
    for (int i = 0; i < 31; i++) put64(mcb, 16 + 8 * i, ctx.a64.x[i]);
    put64(mcb, 16 + 8 * 31, ctx.a64.sp);
    put64(mcb, 16 + 8 * 32, ctx.a64.pc);
    put32(mcb, 16 + 8 * 33, ctx.a64.pstate);
    memcpy(mcb + 288, ctx.a64.v, 512);
    put32(mcb, 800, ctx.a64.fpsr);
    put32(mcb, 804, ctx.a64.fpcr);
    uint8_t sib[kSi] = {};
    put32(sib, 0, (uint32_t)sig);
    put32(sib, 8, rec.code);
    put32(sib, 12, rec.pid);
    put32(sib, 16, rec.uid);
    put32(sib, 20, rec.status);
    put64(sib, 24, abi64::va_or_null(rec.addr));
    if (!m.write(uc, ucb, kUc) || !m.write(mc, mcb, kMc) || !m.write(si, sib, kSi)) {
        std::lock_guard<std::mutex> g(ipc.mu);
        terminate_by_signal(*this, t, 4);   // xnu: bad stack -> SIGILL
        return false;
    }
    cpu::Context n = ctx;
    n.a64.x[0] = abi64::va(act.handler);
    n.a64.x[1] = (act.flags & kSA_SIGINFO) ? 30 : 1;
    n.a64.x[2] = (uint64_t)sig;
    n.a64.x[3] = abi64::va(si);
    n.a64.x[4] = abi64::va(uc);
    n.a64.x[30] = 0;
    n.a64.sp = abi64::va(sp);
    n.a64.pc = abi64::va(act.tramp);
    th.cpu->load(n);
    if (trace) fprintf(stderr, "[sig] %d/t%llu deliver %d -> handler 0x%llx (pc was 0x%llx)\n", t.pid, (unsigned long long)th.tid, sig,
                       (unsigned long long)abi64::va(act.handler), (unsigned long long)ctx.a64.pc);
    return true;
}

void Kernel::sigreturn64(uint32_t uc) {
    Thread& th = thread();
    mem::GuestMem& m = mem();
    uint8_t ucb[56];
    if (!m.read(uc, ucb, 56)) { exit_task(task(), 139); return; }
    uint32_t mask; uint64_t mcp;
    memcpy(&mask, ucb + 4, 4); memcpy(&mcp, ucb + 48, 8);
    uint8_t mcb[816];
    if (!m.read((uint32_t)abi64::win(mcp), mcb, 816)) { exit_task(task(), 139); return; }
    cpu::Context ctx;
    cpu().save(ctx);
    memcpy(ctx.a64.x, mcb + 16, 8 * 31);
    memcpy(&ctx.a64.sp, mcb + 16 + 8 * 31, 8);
    memcpy(&ctx.a64.pc, mcb + 16 + 8 * 32, 8);
    uint32_t ps; memcpy(&ps, mcb + 16 + 8 * 33, 4);
    ctx.a64.pstate = (ctx.a64.pstate & ~0xf0000000u) | (ps & 0xf0000000u);   // NZCV only (user cannot set mode bits)
    memcpy(ctx.a64.v, mcb + 288, 512);
    memcpy(&ctx.a64.fpsr, mcb + 800, 4);
    memcpy(&ctx.a64.fpcr, mcb + 804, 4);
    cpu().load(ctx);
    th.sigmask = mask & ~((1u << 8) | (1u << 16));
    if (trace) fprintf(stderr, "[sig] %d/t%llu sigreturn -> pc 0x%llx\n", task().pid, (unsigned long long)th.tid, (unsigned long long)ctx.a64.pc);
}

void Kernel::sigreturn(uint32_t uc) {
    Thread& th = thread();
    mem::GuestMem& m = mem();
    if (m.is64) { sigreturn64(uc); return; }
    uint32_t mask = m.r32(uc + 4), mc = m.r32(uc + 28);
    cpu::Context ctx;
    cpu().save(ctx);
    uint32_t ss[17];
    if (!m.read(mc + 12, ss, 68)) { exit_task(task(), 139); return; }
    for (int i = 0; i < 16; i++) ctx.r[i] = ss[i];
    ctx.cpsr = (ss[16] & ~0x1fu) | 0x10;
    m.read(mc + 80, ctx.ext, 256);
    ctx.fpscr = m.r32(mc + 336);
    cpu().load(ctx);
    th.sigmask = mask & ~((1u << 8) | (1u << 16));
    if (trace) fprintf(stderr, "[sig] %d/t%llu sigreturn -> pc 0x%08x\n", task().pid, (unsigned long long)th.tid, ctx.r[15]);
}

// proc_info(callnum, pid, flavor, u64 arg (r3:r4), buffer (r5), buffersize (r6)): only the calls launchd and ps-style
// tools use first. 1 = LISTPIDS (all tasks), 2 = PIDINFO flavor 13 (proc_bsdshortinfo, 64 bytes).
// Wall-clock start time of a task, in microseconds since 1970.
static uint64_t task_start_unix_us(const Task& t) {
    using namespace std::chrono;
    int64_t now_steady = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
    int64_t now_wall = duration_cast<microseconds>(system_clock::now().time_since_epoch()).count();
    return (uint64_t)(now_wall - (now_steady - (int64_t)t.start_ns) / 1000);
}

// sysctl {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid} / {.., KERN_PROC_ALL}: struct kinfo_proc in
// the armv7 layout (492 bytes: extern_proc 196 + eproc 296). SpringBoard checks a launched app
// with kqueue(EVFILT_PROC) + KERN_PROC_PID and drops the watch when the sysctl fails, so it never
// learns that the app exited (a tap on the icon then shows the launch image forever).
bool kern_proc_sysctl(Kernel& k, const int* mib, uint32_t namelen, std::vector<uint8_t>& out) {
    if (namelen == 2 && mib[0] == 1 && mib[1] == 12) {   // KERN_CLOCKRATE: struct clockinfo {hz, tick, tickadj, stathz, profhz}
        uint32_t ci[5] = {100, 10000, 0, 100, 100};
        out.assign((uint8_t*)ci, (uint8_t*)ci + sizeof ci);
        return true;
    }
    if (namelen < 3 || mib[0] != 1 || mib[1] != 14) return false;
    int op = mib[2];
    if (op < 0 || op > 6) return false;   // KERN_PROC_ALL..RUID (LCID and others: not ours)
    if (op >= 2 && namelen < 4) return true;
    if (op == 4) return true;   // KERN_PROC_TTY: no process has a controlling tty
    std::lock_guard<std::mutex> g(k.ipc.mu);
    for (auto& tp : k.tasks) {
        Task& t = *tp;
        if (t.reaped) continue;
        if (op == 1 && (namelen < 4 || t.pid != mib[3])) continue;
        if (op == 2 && t.pgid != mib[3]) continue;                       // KERN_PROC_PGRP
        if (op == 3 && t.pgid != mib[3]) continue;                       // KERN_PROC_SESSION (sid == pgid here)
        if (op == 5 && (int)t.euid != mib[3]) continue;                  // KERN_PROC_UID
        if (op == 6 && (int)t.uid != mib[3]) continue;                   // KERN_PROC_RUID
        // 64-bit tasks get the LP64 layout (648 bytes: extern_proc 296 + eproc 352; offsets from
        // the macOS SDK, which shares the struct). The armv7 one stays as it was.
        const bool lp = k.mem().is64;
        uint8_t b[648] = {};
        const size_t bsz = lp ? 648 : 492;
        auto put = [&](int off, uint32_t v) { memcpy(b + off, &v, 4); };
        uint64_t st = task_start_unix_us(t);
        if (lp) { uint64_t sec = st / 1000000; memcpy(b, &sec, 8); put(8, (uint32_t)(st % 1000000)); }
        else { put(0, (uint32_t)(st / 1000000)); put(4, (uint32_t)(st % 1000000)); }   // p_starttime
        const int pf = lp ? 32 : 16, pc = lp ? 240 : 160, px = lp ? 280 : 188;
        put(pf, 0x00004004 | (t.sugid ? 0x100u : 0u));                        // p_flag: P_EXEC | P_CONTROLT-free (| P_SUGID)
        b[pf + 4] = t.zombie ? 5 : t.stopped ? 4 : 2;                         // p_stat: SZOMB / SSTOP / SRUN
        put(pf + 8, t.pid); put(pf + 12, t.ppid);                             // p_pid, p_oppid
        b[pc] = 31; b[pc + 1] = 31; b[pc + 2] = (uint8_t)(int8_t)t.nice;      // p_priority, p_usrpri, p_nice
        std::string comm = t.exe.substr(t.exe.rfind('/') + 1);
        memcpy(b + pc + 3, comm.c_str(), std::min<size_t>(comm.size(), 16));  // p_comm[17]
        put(px, (uint16_t)((t.wait_status >> 8) & 0xff));                     // p_xstat
        const int e = lp ? 296 : 196;                                         // eproc
        const int pr = lp ? 96 : 80, uc = lp ? 120 : 104, ep = lp ? 264 : 220;
        put(e + pr, t.uid); put(e + pr + 4, t.svuid); put(e + pr + 8, t.gid); put(e + pr + 12, t.svgid);   // pcred p_ruid/svuid/rgid/svgid
        put(e + pr + 16, 1);
        put(e + uc, 1); put(e + uc + 4, t.euid);                                            // ucred: version, uid
        {   // ngroups (short) and groups[16]: the same list getgroups returns
            size_t ng = std::min<size_t>(t.groups.size(), 16);
            b[e + uc + 8] = (uint8_t)ng;
            for (size_t gi = 0; gi < ng; gi++) put(e + uc + 12 + 4 * (int)gi, t.groups[gi]);
        }
        put(e + ep, t.ppid); put(e + ep + 4, t.pgid); put(e + ep + 12, 0xffffffffu); put(e + ep + 16, 0); // e_ppid, e_pgid, e_tdev NODEV, e_tpgid
        out.insert(out.end(), b, b + bsz);
        if (op == 1) break;
    }
    return true;
}

// proc_info(callnum, pid, flavor, u64 arg (r3:r4), buffer (r5), buffersize (r6)), bsd/kern/proc_info.c. Layouts from
// sys/proc_info.h. Calls: 1 LISTPIDS, 2 PIDINFO, 3 PIDFDINFO, 5 SETCONTROL, 8 DIRTYCONTROL; the rest (KERNMSGBUF 4,
// FILEPORTINFO 6, TERMINATE 7) and unknown flavors: EINVAL.
namespace {

int open_fd_count(Task& t) {
    std::lock_guard<std::mutex> g(t.fds.mu);
    int n = 0;
    for (auto& e : t.fds.v) if (e.f) n++;
    return n;
}

// struct proc_bsdinfo (136 bytes).
void fill_bsdinfo(Task& t, uint8_t* b) {
    auto put = [&](int off, uint32_t v) { memcpy(b + off, &v, 4); };
    put(0, is_sess_leader(t) ? 0x20u /* PROC_FLAG_SLEADER */ : 0u);
    put(4, t.zombie ? 5 /* SZOMB */ : t.stopped ? 4 /* SSTOP */ : 2 /* SRUN */);
    put(8, t.stopped ? (uint32_t)t.stop_sig : (uint32_t)((t.wait_status >> 8) & 0xff));
    put(12, t.pid); put(16, t.ppid);
    put(20, t.euid); put(24, t.egid); put(28, t.uid); put(32, t.gid); put(36, t.svuid); put(40, t.svgid);
    std::string comm = t.exe.substr(t.exe.rfind('/') + 1);
    memcpy(b + 48, comm.c_str(), std::min<size_t>(comm.size(), 15));
    memcpy(b + 64, comm.c_str(), std::min<size_t>(comm.size(), 31));
    put(96, (uint32_t)open_fd_count(t)); put(100, t.pgid);
    put(108, 0xffffffffu /* e_tdev NODEV */);
    put(116, (uint32_t)t.nice);
    uint64_t st = task_start_unix_us(t);
    uint64_t sec = st / 1000000, usec = st % 1000000;
    memcpy(b + 120, &sec, 8); memcpy(b + 128, &usec, 8);
}

// struct proc_taskinfo (96 bytes).
void fill_taskinfo(Task& t, uint8_t* b) {
    auto put = [&](int off, uint32_t v) { memcpy(b + off, &v, 4); };
    uint64_t vsz = 64u << 20, rsz = 4u << 20;   // like task_info TASK_BASIC_INFO
    memcpy(b + 0, &vsz, 8); memcpy(b + 8, &rsz, 8);
    uint64_t u, s;
    task_times_us(t, u, s);
    u *= 1000; s *= 1000;   // ns
    memcpy(b + 16, &u, 8); memcpy(b + 24, &s, 8);
    put(48, 1 /* pti_policy: TIMESHARE */);
    put(84, (uint32_t)t.threads.size()); put(88, 1); put(92, 31);   // threadnum, numrunning, priority
}

Ret proc_listpids(Kernel& k, uint32_t type, uint32_t typeinfo, uint32_t buf, uint32_t size) {
    int live = 0;
    for (auto& t : k.tasks) if (t && !t->reaped) live++;
    if (!buf) return Ret::ok((int64_t)(live + 20) * 4);
    if (size < 4) return Ret::fail(ENOMEM);
    uint32_t want = size / 4;
    std::vector<int32_t> pids;
    for (auto& tp : k.tasks) {
        Task* t = tp.get();
        if (!t || t->reaped) continue;
        bool skip = false;
        switch (type) {
        case 1: break;                                    // PROC_ALL_PIDS
        case 2: skip = t->pgid != (int)typeinfo; break;   // PROC_PGRP_ONLY
        case 3: skip = true; break;                       // PROC_TTY_ONLY: no controlling terminals here
        case 4: skip = t->euid != typeinfo; break;        // PROC_UID_ONLY
        case 5: skip = t->uid != typeinfo; break;         // PROC_RUID_ONLY
        case 6: skip = t->ppid != (int)typeinfo; break;   // PROC_PPID_ONLY
        default: skip = true; break;
        }
        if (skip) continue;
        pids.push_back(t->pid);
        if (pids.size() >= want) break;
    }
    uint32_t n = (uint32_t)pids.size() * 4;
    if (n && !k.mem().write(buf, pids.data(), n)) return Ret::fail(EFAULT);
    return Ret::ok(n);
}

// PROC_PIDLISTFDS: struct proc_fdinfo {int32 fd; uint32 type}[]; type from the host object behind the fd.
Ret proc_listfds(Kernel& k, Task& t, uint32_t buf, uint32_t size) {
    std::vector<uint32_t> out;
    {
        std::lock_guard<std::mutex> g(t.fds.mu);
        for (size_t i = 0; i < t.fds.v.size(); i++) {
            auto& f = t.fds.v[i].f;
            if (!f) continue;
            uint32_t ty = 1;   // PROX_FDTYPE_VNODE
            if (f->kqueue) ty = 5;
            else if (f->psem) ty = 4;
#ifndef IOS_USER_VFS_EXTERN
            else if (f->fd >= 0) {
                struct stat st;
                if (fstat(f->fd, &st) == 0) { if (S_ISSOCK(st.st_mode)) ty = 2; else if (S_ISFIFO(st.st_mode)) ty = 6; }
            }
#endif
            out.push_back((uint32_t)i); out.push_back(ty);
        }
    }
    uint32_t n = (uint32_t)(out.size() / 2) * 8;
    if (!buf) return Ret::ok(n);
    n = std::min(n, size & ~7u);
    if (n && !k.mem().write(buf, out.data(), n)) return Ret::fail(EFAULT);
    return Ret::ok(n);
}

Ret proc_pidinfo(Kernel& k, int pid, uint32_t flavor, uint64_t arg, uint32_t buf, uint32_t size) {
    uint32_t need;
    switch (flavor) {
    case 1: need = buf ? 8 : 0; break;     // PIDLISTFDS
    case 2: need = 136 + 96; break;        // PIDTASKALLINFO
    case 3: need = 136; break;             // PIDTBSDINFO
    case 4: need = 96; break;              // PIDTASKINFO
    case 5: need = 112; break;             // PIDTHREADINFO
    case 6: need = 8; break;               // PIDLISTTHREADS
    case 11: need = 1024; break;           // PIDPATHINFO (MAXPATHLEN)
    case 12:                               // PIDWORKQUEUEINFO
        if (pid == 0) return Ret::fail(EINVAL);
        need = 16;
        break;
    case 13: need = 64; break;             // PIDT_SHORTBSDINFO
    case 17: need = 56; break;             // PIDUNIQIDENTIFIERINFO (xnu-2422)
    case 18: need = 136 + 56; break;       // PIDT_BSDINFOWITHUNIQID (xnu-2422): bsdinfo + uniqidentifierinfo
    case 20:                               // PIDCOALITIONINFO (xnu-2782): launchd asserts on any errno but ESRCH
        if (!profile::ios8plus()) return Ret::fail(EINVAL);
        need = 32;
        break;
    default: return Ret::fail(EINVAL);
    }
    if (size < need && flavor != 11) return Ret::fail(ENOMEM);
    if (flavor == 11 && size > 4096) return Ret::fail(EOVERFLOW);
    Task* t = k.find_task(pid);
    // BSDINFO / SHORTBSDINFO / PATHINFO may look at zombies (arg != 0 for the first two); the rest need a live task.
    if (!t || t->reaped) return Ret::fail(ESRCH);
    if (t->zombie && flavor != 11 && flavor != 13 && flavor != 3 && flavor != 18) return Ret::fail(ESRCH);
    switch (flavor) {
    case 1: return proc_listfds(k, *t, buf, size);
    case 2: case 3: {
        uint8_t b[136 + 96] = {};
        fill_bsdinfo(*t, b);
        if (flavor == 2) fill_taskinfo(*t, b + 136);
        if (!k.mem().write(buf, b, need)) return Ret::fail(EFAULT);
        return Ret::ok(need);
    }
    case 4: {
        uint8_t b[96] = {};
        fill_taskinfo(*t, b);
        if (!k.mem().write(buf, b, 96)) return Ret::fail(EFAULT);
        return Ret::ok(96);
    }
    case 5: {   // arg = thread unique id
        Thread* th = nullptr;
        for (Thread* x : t->threads) if (x->tid == arg) { th = x; break; }
        if (!th) return Ret::fail(ESRCH);
        uint8_t b[112] = {};
        auto put = [&](int off, uint32_t v) { memcpy(b + off, &v, 4); };
        put(16, 0); put(20, 1 /* TIMESHARE */); put(24, 4 /* TH_STATE_WAITING */); put(32, 0);
        put(36, 31); put(40, 31); put(44, 63);
        if (!k.mem().write(buf, b, 112)) return Ret::fail(EFAULT);
        return Ret::ok(112);
    }
    case 6: {   // uint64 thread ids
        std::vector<uint64_t> ids;
        for (Thread* x : t->threads) ids.push_back(x->tid);
        uint32_t n = std::min<uint32_t>((uint32_t)ids.size() * 8, size & ~7u);
        if (n && !k.mem().write(buf, ids.data(), n)) return Ret::fail(EFAULT);
        return Ret::ok(n);
    }
    case 11: {
        uint32_t n = (uint32_t)std::min<size_t>(t->exe.size() + 1, size);
        if (!n || !k.mem().write(buf, t->exe.c_str(), n)) return Ret::fail(EFAULT);
        return Ret::ok(n - 1);
    }
    case 12: {
        uint32_t b[4] = {(uint32_t)t->wq_threads, (uint32_t)std::max(0, t->wq_threads - t->wq_idle), 0, 0};
        if (!k.mem().write(buf, b, 16)) return Ret::fail(EFAULT);
        return Ret::ok(16);
    }
    case 17: case 18: {
        // proc_uniqidentifierinfo: p_uuid[16] (executable LC_UUID; not tracked, zero), u64 p_uniqueid,
        // u64 p_puniqueid, 3 reserved u64. Pids are never reused here, so the pid serves as unique id.
        uint8_t b[136 + 56] = {};
        uint8_t* u = b;
        if (flavor == 18) { fill_bsdinfo(*t, b); u = b + 136; }
        uint64_t uid = (uint64_t)t->pid, puid = (uint64_t)t->ppid;
        memcpy(u + 16, &uid, 8); memcpy(u + 24, &puid, 8);
        if (!k.mem().write(buf, b, need)) return Ret::fail(EFAULT);
        return Ret::ok(need);
    }
    case 20: {   // proc_pidcoalitioninfo {u64 coalition_id; 3 reserved}: one coalition (launchd's, id 1) for all
        uint64_t b[4] = {1, 0, 0, 0};
        if (!k.mem().write(buf, b, 32)) return Ret::fail(EFAULT);
        return Ret::ok(32);
    }
    case 13: {
        uint8_t b[64] = {};
        auto put = [&](int off, uint32_t v) { memcpy(b + off, &v, 4); };
        put(0, t->pid); put(4, t->ppid); put(8, t->pgid);
        put(12, t->zombie ? 5 /* SZOMB */ : t->stopped ? 4 /* SSTOP */ : 2 /* SRUN */);
        std::string comm = t->exe.substr(t->exe.rfind('/') + 1);
        memcpy(b + 16, comm.c_str(), std::min<size_t>(comm.size(), 15));
        if (!k.mem().write(buf, b, 64)) return Ret::fail(EFAULT);
        return Ret::ok(64);
    }
    }
    return Ret::fail(EINVAL);
}

// PROC_PIDFDINFO(pid, flavor, fd): VNODEINFO (1) and VNODEPATHINFO (2) for fds that are files; other flavors
// are EINVAL (the fd type does not match, or not implemented).
Ret proc_pidfdinfo(Kernel& k, int pid, uint32_t flavor, int fd, uint32_t buf, uint32_t size) {
    uint32_t need;
    switch (flavor) {
    case 1: need = 176; break;
    case 2: need = 24 + 152 + 1024; break;
    case 3: case 4: case 5: case 6: case 7: case 8: return Ret::fail(EINVAL);
    default: return Ret::fail(EINVAL);
    }
    if (size < need) return Ret::fail(ENOMEM);
    Task* t = k.find_task(pid);
    if (!t || t->reaped || t->zombie) return Ret::fail(ESRCH);
    FileRef f = t->fds.get(fd);
    if (!f) return Ret::fail(EBADF);
#ifdef IOS_USER_VFS_EXTERN
    return Ret::fail(EINVAL);
#else
    if (f->fd < 0 || f->kqueue || f->psem) return Ret::fail(EBADF);
    struct stat st;
    if (fstat(f->fd, &st) < 0) return Ret::fail(EBADF);
    if (S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode)) return Ret::fail(EBADF);   // not a vnode
    std::vector<uint8_t> b(need, 0);
    auto put32 = [&](int off, uint32_t v) { memcpy(b.data() + off, &v, 4); };
    auto put64 = [&](int off, uint64_t v) { memcpy(b.data() + off, &v, 8); };
    int fl = fcntl(f->fd, F_GETFL);
    bool cloexec;
    {
        std::lock_guard<std::mutex> g(t->fds.mu);
        cloexec = (size_t)fd < t->fds.v.size() && t->fds.v[fd].cloexec;
    }
    put32(0, fl < 0 ? 0u : (uint32_t)fl);
    put32(4, cloexec ? 2u /* PROC_FP_CLEXEC */ : 0u);
    put64(8, (uint64_t)lseek(f->fd, 0, SEEK_CUR));
    put32(16, 1);                                  // fi_type: PROX_FDTYPE_VNODE
    uint8_t* v = b.data() + 24;                    // vnode_info: vinfo_stat (136), vi_type, vi_pad, fsid
    auto v32 = [&](int off, uint32_t x) { memcpy(v + off, &x, 4); };
    auto v64 = [&](int off, uint64_t x) { memcpy(v + off, &x, 8); };
    v32(0, (uint32_t)st.st_dev);
    uint16_t m = (uint16_t)st.st_mode, nl = (uint16_t)st.st_nlink;
    memcpy(v + 4, &m, 2); memcpy(v + 6, &nl, 2);
    v64(8, (uint64_t)st.st_ino); v32(16, 0); v32(20, 0);   // all host files are owned by root
    v64(24, (uint64_t)st.st_atimespec.tv_sec); v64(32, (uint64_t)st.st_atimespec.tv_nsec);
    v64(40, (uint64_t)st.st_mtimespec.tv_sec); v64(48, (uint64_t)st.st_mtimespec.tv_nsec);
    v64(56, (uint64_t)st.st_ctimespec.tv_sec); v64(64, (uint64_t)st.st_ctimespec.tv_nsec);
    v64(88, (uint64_t)st.st_size); v64(96, (uint64_t)st.st_blocks);
    v32(104, (uint32_t)st.st_blksize); v32(112, (uint32_t)st.st_gen);
    v32(116, (uint32_t)st.st_rdev);
    v32(136, S_ISDIR(st.st_mode) ? 2u : S_ISREG(st.st_mode) ? 1u : S_ISCHR(st.st_mode) ? 4u : 0u);   // vi_type: VREG 1, VDIR 2, VCHR 4
    if (flavor == 2) memcpy(b.data() + 24 + 152, f->gpath.c_str(), std::min<size_t>(f->gpath.size(), 1023));
    if (!k.mem().write(buf, b.data(), need)) return Ret::fail(EFAULT);
    return Ret::ok(need);
#endif
}

}  // namespace

Ret sys_proc_info(Kernel& k, const uint32_t* a) {
    std::unique_lock<std::mutex> lk(k.ipc.mu);
    uint32_t call = a[0], buf = a[5], size = a[6];
    int pid = (int)a[1];
    uint64_t arg = (uint64_t)a[3] | ((uint64_t)a[4] << 32);
    switch (call) {
    case 1: return proc_listpids(k, (uint32_t)pid, a[2], buf, size);
    case 2: return proc_pidinfo(k, pid, a[2], arg, buf, size);
    case 3: return proc_pidfdinfo(k, pid, a[2], (int)(uint32_t)arg, buf, size);
    case 5: return Ret::ok(0);  // SETCONTROL (e.g. vm resource owner): accept
    case 9: {   // PIDRUSAGE (xnu-2782 proc_pid_rusage): rusage_info_v0..v3, zombies too. launchd reads it for
                // every exited job and asserts on failure. No usage accounting here: zeros.
        if (!profile::ios8plus()) return Ret::fail(EINVAL);
        static const uint32_t sizes[4] = {96, 144, 160, 232};
        if (a[2] > 3) return Ret::fail(EINVAL);
        Task* t = k.find_task(pid);
        if (!t || t->reaped) return Ret::fail(ESRCH);
        std::vector<uint8_t> z(sizes[a[2]], 0);
        if (!k.mem().write(buf, z.data(), (uint32_t)z.size())) return Ret::fail(EFAULT);
        return Ret::ok(0);
    }
    case 7:     // TERMINATE: proc_terminate(), sudden termination
    case 8: {   // DIRTYCONTROL (iOS 6 launchd / proc_*_dirty): 1 TRACK, 2 SET, 3 GET
        // xnu proc_terminate() / proc_dirtycontrol(), bsd/kern/proc_info.c. p_dirty bits (sys/proc.h):
        // TRACK 1, ALLOW_IDLE_EXIT 2, DIRTY 4 (set by self), SHUTDOWN 8 (set by others), TERMINATED 0x10.
        // launchd tracks EnableTransactions jobs; libvproc marks them dirty while a transaction is open.
        // At shutdown launchd calls proc_terminate on each job: clean tracked jobs get SIGKILL, others
        // SIGTERM. Without it launchd falls back to SIGTERM, which these daemons ignore, and waits its
        // 20 s exit timeout before SIGKILL.
        enum : uint32_t { TRACK = 1, IDLE = 2, DIRTY = 4, SHUT = 8, TERM = 0x10 };
        // pid 0 is not "self" here: in xnu it names the kernel proc, which is never dirty-tracked, so
        // a SET fails there too (launchd sends one SET for pid 0 at boot).
        if (pid <= 0) return Ret::fail(call == 7 ? EINVAL : ESRCH);
        Task* t = k.find_task(pid);
        if (!t || t->reaped) return Ret::fail(ESRCH);
        Task& me = k.task();
        auto kill_it = [&](int sig) {
            if (t->zombie) return;
            SigInfoRec ri; ri.pid = me.pid; ri.uid = me.uid;
            fprintf(stderr, "[sig] %d: proc_%s(%d) -> signal %d\n", me.pid, call == 7 ? "terminate" : "set_dirty", pid, sig);
            k.post_signal(*t, sig, &ri);
        };
        if (call == 7) {
            t->p_dirty |= TERM;
            int sig = (t->p_dirty & (TRACK | DIRTY | SHUT)) == TRACK ? 9 /* SIGKILL */ : 15 /* SIGTERM */;
            kill_it(sig);
            // On the device the victim dies before the caller runs on: its threads are woken at a higher
            // priority than launchd's and exit at once. Here the task lingers until every host thread
            // stops, so launchd went on and handled the next request first. backboardd stops an early
            // SpringBoard and starts it again right away; that StartJob found the job still running
            // ("Tried to dispatch an already active job") and was dropped, and SpringBoard never came
            // back. Wait (bounded) for the death, so the NOTE_EXIT is queued before launchd returns.
            if (t != &me && t->exiting) {
                auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                k.ipc.cv.wait_until(lk, until, [&] { Task* x = k.find_task(pid); return !x || x->zombie; });
            }
            return Ret::ok((uint32_t)sig);
        }
        uint32_t pc = a[3];
        bool self = t == &me;
        if (a[2] == 1) {
            if ((pc & (TRACK | IDLE)) == IDLE || (t->p_dirty & TERM)) return Ret::fail(EINVAL);
            t->p_dirty |= pc & (TRACK | IDLE);   // cumulative
            return Ret::ok(0);
        }
        if (a[2] == 2) {
            if (!(t->p_dirty & TRACK)) return Ret::fail(EINVAL);
            if (pc && (t->p_dirty & TERM)) return Ret::fail(EBUSY);
            uint32_t flag = self ? DIRTY : SHUT;
            bool kill = false;
            if (pc && !(t->p_dirty & flag)) t->p_dirty |= flag;
            else if (!pc && (t->p_dirty & flag)) {
                // xnu tests (!p_dirty & P_DIRTY), which is always false for a non-zero p_dirty: clearing
                // SHUTDOWN never kills there. Kept as is.
                if (flag == DIRTY && (t->p_dirty & TERM)) kill = true;
                if (kill) t->p_dirty |= TERM;
                t->p_dirty &= ~flag;
            } else return Ret::fail(EALREADY);
            if (kill) kill_it(9);
            return Ret::ok(0);
        }
        if (a[2] == 3) {
            // Flags are the return value (libproc proc_get_dirty: *flags = __proc_info(...)).
            uint32_t f = 0;
            if (t->p_dirty & TRACK) f = 1u | ((t->p_dirty & IDLE) ? 2u : 0u) | ((t->p_dirty & DIRTY) ? 4u : 0u);
            return Ret::ok(f);
        }
        return Ret::fail(EINVAL);
    }
    default: break;
    }
    fprintf(stderr, "[bsd] [%d] proc_info call %u flavor %u unsupported -> EINVAL\n", k.task().pid, call, a[2]);
    return Ret::fail(EINVAL);
}
Ret sys_ok(Kernel&, const uint32_t*) { return Ret::ok(0); }

void register_bsd_proc(SyscallTable& t) {
    t.bsd[34] = sys_ok;    // chflags
    t.bsd[35] = sys_ok;    // fchflags
    // Credentials, groups, limits and accounting live in this file (see the misc block above).
    t.bsd[49] = sys_getlogin; t.bsd[50] = sys_setlogin;
    t.bsd[23] = sys_setuid; t.bsd[126] = sys_setreuid; t.bsd[127] = sys_setregid;
    t.bsd[181] = sys_setgid; t.bsd[182] = sys_setegid; t.bsd[183] = sys_seteuid;
    t.bsd[79] = sys_getgroups; t.bsd[80] = sys_setgroups; t.bsd[243] = sys_setgroups;   // initgroups
    t.bsd[173] = sys_waitid; t.bsd[416] = sys_waitid;
    t.bsd[122] = sys_settimeofday; t.bsd[140] = sys_adjtime; t.bsd[250] = sys_minherit;
    t.bsd[194] = sys_getrlimit; t.bsd[195] = sys_setrlimit; t.bsd[89] = sys_getdtablesize;
    t.bsd[327] = sys_issetugid; t.bsd[96] = sys_setpriority; t.bsd[100] = sys_getpriority; t.bsd[117] = sys_getrusage;
    t.bsd[336] = sys_proc_info;
    t.bsd[26] = sys_ptrace;
    // __mac_syscall: no MAC policy is loaded, like a kernel without the Sandbox kext. Returning 0
    // is wrong: sandbox_check() then reads its untouched result field as "denied" and launchd
    // answers every bootstrap look_up with BOOTSTRAP_NOT_PRIVILEGED (1100).
    t.bsd[381] = [](Kernel&, const uint32_t*) { return Ret::fail(ENOSYS); };
    t.bsd[2] = sys_fork;
    t.bsd[7] = sys_wait4;
    t.bsd[400] = sys_wait4;   // wait4_nocancel
    t.bsd[20] = sys_getpid;
    t.bsd[37] = sys_kill;
    t.bsd[39] = sys_getppid;
    t.bsd[52] = sys_sigpending;
    t.bsd[59] = sys_execve;
    t.bsd[66] = sys_vfork;
    t.bsd[81] = sys_getpgrp;
    t.bsd[82] = sys_setpgid;
    t.bsd[83] = sys_setitimer;
    t.bsd[86] = sys_getitimer;
    t.bsd[330] = sys_sigwait;
    t.bsd[422] = sys_sigwait;   // __sigwait_nocancel
    t.bsd[111] = sys_sigsuspend;
    t.bsd[410] = sys_sigsuspend;  // sigsuspend_nocancel
    t.bsd[147] = sys_setsid;
    t.bsd[151] = sys_getpgid;
    t.bsd[184] = sys_sigreturn;
    t.bsd[244] = sys_posix_spawn;
    t.bsd[310] = sys_getsid;
    t.bsd[328] = sys_pthread_kill;
}

bool Kernel::kill_for_code_pool(bool suspended_only) {
    std::lock_guard<std::mutex> lk(ipc.mu);
    // Apps only, installed (App Store / IPA) and stock (/Applications/X.app), as jetsam would: system daemons
    // and SpringBoard are respawned by launchd and would just fill the cache again. With no app running, the
    // cache is too small for iOS itself: the run ends (out of JIT cache), the last resort.
    // Apps the guest has suspended (SpringBoard's background apps) go first, as jetsam picks them
    // (kern_memorystatus.c), so the app on screen is closed only when no background app is left.
    Task* best = nullptr;
    size_t best_n = 0;
    bool best_susp = false;
    for (auto& tp : tasks) {
        Task& t = *tp;
        if (t.zombie || t.exiting || t.pid <= 1) continue;
        const bool stock = t.exe.rfind("/Applications/", 0) == 0;
        if (!stock && t.exe.find("/var/mobile/Applications/") == std::string::npos &&
            !(profile::ios8plus() && t.exe.find("/Containers/Bundle/Application/") != std::string::npos)) continue;
        const bool susp = t.pid_suspended;
        if (suspended_only && !susp) continue;
        const size_t n = t.code_pages.count();
        if (!best || (susp && !best_susp) || (susp == best_susp && n > best_n)) { best = &t; best_n = n; best_susp = susp; }
    }
    if (!best) {
        if (!suspended_only) fprintf(stderr, "[jit] JIT cache full and no app to close\n");
        return false;
    }
    fprintf(stderr, "[jit] JIT cache full: killing pid %d (%s, %s, %zu KB of translated guest code) to free it\n", best->pid,
            best->exe.c_str(), best_susp ? "suspended" : "running", best_n * 4);
    terminate_by_signal(*this, *best, kSIGKILL);
    return true;
}

int Kernel::relieve_memory_pressure(const char* why) {
    std::lock_guard<std::mutex> lk(ipc.mu);
    // Host memory pressure (the app went to the background, or iOS sent it a memory warning): iOS jetsams a
    // suspended app largest footprint first, and all of iOS here is one app. Do what jetsam would do in the
    // guest (xnu kern_memorystatus.c: suspended apps go before anything that is running): SIGKILL the apps the
    // guest has suspended (pid_suspend: SpringBoard's background apps), never the frontmost one, daemons or
    // SpringBoard. Their pool frames go back to the host as the tasks end. Then every task still running gets
    // the pressure note (UIKit: didReceiveMemoryWarning, caches dropped).
    std::vector<Task*> victims;
    for (auto& tp : tasks) {
        Task& t = *tp;
        if (t.zombie || t.exiting || t.pid <= 1 || !t.pid_suspended) continue;
        const std::string& e = t.exe;
        const bool app = e.rfind("/Applications/", 0) == 0 || e.find("/var/mobile/Applications/") != std::string::npos ||
                         e.find("/Containers/Bundle/Application/") != std::string::npos;
        if (app) victims.push_back(&t);
    }
    int killed = 0;
    for (Task* t : victims) {   // collected first: exit may change `tasks`
        if (t->zombie || t->exiting) continue;
        fprintf(stderr, "[jetsam] %s: killing suspended pid %d (%s)\n", why, t->pid, t->exe.c_str());
        // Release the pid_suspend hold first so the parked threads can run to their exit.
        t->pid_suspended = false;
        hold_task(*t, 2, false);
        terminate_by_signal(*this, *t, kSIGKILL);
        killed++;
    }
    // Pressure note to the running apps only. xnu-2050 vm_pressure_notify wakes one candidate at a time, and on a
    // device memory warnings go to apps (UIKit); a broadcast to every daemon's libdispatch kqueue at once is
    // nothing a real system does (the first background on the iPhone host, 53 kqueues, came just before guest
    // networking stopped; cause not proven).
    int noted = 0;
    for (auto& tp : tasks) {
        Task& t = *tp;
        if (t.zombie || t.exiting || t.pid <= 1 || t.pid_suspended) continue;
        const std::string& e = t.exe;
        if (e.rfind("/Applications/", 0) == 0 || e.find("/var/mobile/Applications/") != std::string::npos ||
            e.find("/Containers/Bundle/Application/") != std::string::npos)
            noted += kq_post_vm_pressure(&t);
    }
    fprintf(stderr, "[jetsam] %s: %d suspended app(s) killed, pressure note to %d kqueue(s)\n", why, killed, noted);
    return killed;
}

}  // namespace kern
