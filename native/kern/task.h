// Guest tasks and threads. One host process can hold many tasks; each task has its own guest
// address space, port name space, fd table, cwd and pid. Each guest thread is one host thread
// with its own Jit.
#pragma once
#ifdef IOS_USER_COOPERATIVE
#include "sched/restart.h"
#include "sched/sched.h"
#endif
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <pthread.h>
#include <set>
#include <vector>

#include "cpu/cpu.h"
#include "kern/ipc/ipc.h"
#include "mem/guest_mem.h"

namespace cpu { class ExclusiveMonitorHandle; }

namespace kern {

constexpr int32_t kInSysGles = 0x40000000;   // Thread::in_sys while in a guest GL call

struct Thread;

struct SigAction { uint32_t handler = 0, tramp = 0, mask = 0, flags = 0; };
// siginfo fields for a pending signal (xnu siginfo_t): si_code, si_pid, si_uid, si_status, si_addr.
// code 0x10001 = SI_USER. fsr / exc fill the signal frame's exception state for faults.
struct SigInfoRec { uint32_t code = 0x10001, pid = 0, uid = 0, status = 0, addr = 0, exc = 0, fsr = 0; };

// An open host file description. Guest fds in any task point at these (dup, fork and
// SCM_RIGHTS share one), and the host fd closes when the last reference goes.
struct HostFile {
    int fd = -1;
    bool keep = false;          // host stdio: never closed
    bool kqueue = false;        // not inherited across fork (like XNU)
    std::string gpath;          // guest path it was opened with (directories: union listing)
    struct DirEnt { std::string name; uint8_t type; uint64_t ino; };
    std::vector<DirEnt> ents;   // getdirentries: overlay + rootfs listing, built on first call
    size_t dpos = 0;
    bool listed = false;
    void* dir = nullptr;
    bool nosigpipe = false;     // fcntl F_SETNOSIGPIPE on a non-socket (stored per open file description)
    std::shared_ptr<void> psem; // POSIX named semaphore behind this fd (kern/bsd_extra.cpp); fd is -1
    std::shared_ptr<void> net;  // net/: emulated PF_ROUTE / PF_SYSTEM socket state (peer end), dropped with the file
    std::shared_ptr<void> fsev; // /dev/fsevents clone (kern/bsd_file.cpp): owns the pipe write end, closed with the file
    std::shared_ptr<struct PtyEnd> pty;   // pty master or slave (kern/pty.cpp)
    explicit HostFile(int f, bool k = false) : fd(f), keep(k) {}
    ~HostFile();
};
using FileRef = std::shared_ptr<HostFile>;

struct FdTable {
    struct Ent { FileRef f; bool cloexec = false; };
    std::mutex mu;
    std::vector<Ent> v;
    // RLIMIT_NOFILE soft / hard limit of the owning task (inherited by fork and exec). install() and
    // install_at() enforce nofile_cur. Both start at 10240 for now: setrlimit(RLIMIT_NOFILE) does not store
    // here yet and launchd raises its own limits through it, so the iOS soft default (256) would break the
    // boot. Once setrlimit stores into these two fields, change nofile_cur to 256.
    uint32_t nofile_cur = 10240, nofile_max = 10240;
    FdTable();
    ~FdTable();                                                   // drops the task's advisory record locks
    // lowest free >= min, below nofile_cur; -1 = EMFILE (callers return EMFILE; min < 0 is -1 too)
    int install(FileRef f, int min = 0, bool cloexec = false);
    bool holds(uint64_t dev, uint64_t ino);                       // some open fd is this host file (dev/ino)
    void release_locks();                                         // task exit: drop advisory record locks
    bool install_at(int fd, FileRef f, bool cloexec = false);     // dup2
    FileRef get(int fd);
    int host(int fd) { auto f = get(fd); return f ? f->fd : -1; }
    bool close(int fd);
    int find_host(int hostfd);                                    // guest fd of a host fd, -1
    void copy_from(FdTable& o, bool fork);                        // fork: drop kqueues; exec: drop cloexec
};

// Advisory record locks (fcntl F_GETLK/F_SETLK/F_SETLKW), shared by every guest task and keyed by the host
// file (st_dev, st_ino). Owner = the task's FdTable (POSIX: per process). end is inclusive, INT64_MAX = EOF.
struct RecLock { int pid = 0; short type = 0; int64_t start = 0, end = 0; };
int reclock_set(FdTable* owner, int pid, uint64_t dev, uint64_t ino, short type, int64_t start, int64_t end);   // 0 | EAGAIN
bool reclock_get(FdTable* owner, uint64_t dev, uint64_t ino, short type, int64_t start, int64_t end, RecLock* out);
void reclock_release(FdTable* owner, uint64_t dev, uint64_t ino);
void reclock_release_all(FdTable* owner);

struct Task {
    int pid = 100;
    int ppid = 1;
    int pgid = 0;
    uint32_t uid = 0, euid = 0, gid = 0, egid = 0;  // credentials (reported only; nothing is enforced)
    uint32_t svuid = 0, svgid = 0;                  // saved ids
    bool sugid = false;                             // P_SUGID: credentials changed (issetugid)
    std::vector<uint32_t> groups{0};                // supplementary groups (getgroups; kinfo_proc ngroups), at most 16
    int sid = 0;                                    // session id (pid of the session leader); 0 = own pid (parentless task)
    bool execed = false;                            // P_EXEC: has run exec / posix_spawn (setpgid on it: EACCES)
    uint32_t csflags = 0x04000001;                  // csops CS_OPS_STATUS (CS_VALID | CS_PLATFORM_BINARY)
    // job control (kern/proc.cpp): SIGSTOP & co. stop every thread; pid_suspend is a separate hold
    // that wait4 never sees.
    bool stopped = false;
    int stop_sig = 0;
    bool stop_unreported = false;            // WUNTRACED has not seen this stop yet
    bool cont_unreported = false;            // WCONTINUED has not seen this continue yet
    bool pid_suspended = false;              // pid_suspend / POSIX_SPAWN_START_SUSPENDED
    // resource limits (RLIMIT_CPU..RLIMIT_NOFILE, RLIM_NLIMITS = 9), priority, accounting
    static constexpr uint64_t kRlimInf = 0x7fffffffffffffffull;
    uint64_t rlim_cur[9] = {kRlimInf, kRlimInf, kRlimInf, 1u << 20, 0, kRlimInf, kRlimInf, 266, 256};
    uint64_t rlim_max[9] = {kRlimInf, kRlimInf, kRlimInf, 67092480, kRlimInf, kRlimInf, kRlimInf, 532, 10240};
    int nice = 0;                            // setpriority(PRIO_PROCESS)
    bool darwin_bg = false;                  // setpriority(PRIO_DARWIN_PROCESS, PRIO_DARWIN_BG)
    std::atomic<uint8_t> qos_ui{0};          // R5b (kern/qos.h): 1 = every host thread of this task goes user-interactive
    uint64_t cru_utime_us = 0, cru_stime_us = 0;   // RUSAGE_CHILDREN: reaped children (and their children)
    uint64_t itimer_vp_interval_us[2] = {}, itimer_vp_value_us[2] = {};   // ITIMER_VIRTUAL / ITIMER_PROF: stored, never fire
    std::string exe;
    mem::GuestMem* mem = nullptr;
    std::vector<uint32_t> bkpt_pending;                 // IOSUSER_BKPT addresses not mapped yet (bit 31: Thumb)
    struct RelBkpt { uint32_t len, off; char kind; };
    std::vector<RelBkpt> bkpt_rel;                       // IOSUSER_BKPT "<kind><maplen>+<off>": at off into the next
                                                         // executable file mapping of exactly maplen bytes (a plug-in)
    std::set<uint32_t> tracepts;                        // IOSUSER_BKPT "p<addr>": re-armed tracepoints
    std::vector<std::pair<uint32_t, uint32_t>> bkpts;   // IOSUSER_BKPT: armed {addr (bit 31: Thumb), original}
    bool bkpt_deferred = false;                         // IOSUSER_BKPT_AFTER: not armed yet
    std::unique_ptr<mem::GuestMem> own_mem;  // tasks created by fork/spawn own their address space
    std::shared_ptr<cpu::ExclusiveMonitorHandle> monitor;
    std::vector<bool> slots;                 // exclusive monitor slots in use
    ipc::Space space;
    std::vector<Thread*> threads;            // live threads (under Ipc::mu)
    ipc::PortRef self;                       // task kobject port
    ipc::PortRef special[8];                 // task special ports (TASK_BOOTSTRAP_PORT = 4 ...)
    struct ExcHandler { ipc::PortRef port; uint32_t behavior = 1, flavor = 13; };
    ExcHandler exc[14];                      // task_set_exception_ports, by exception type (EXC_TYPES_COUNT)
    ipc::PortRef registered[3];              // mach_ports_register / lookup
    uint32_t mmap_hint = 0x00100000;
    std::atomic<int> fork_gate{0};           // soft memory: forks in progress; other threads park outside the Jit (Kernel::fork_quiesce)
    std::atomic<bool> exiting{false};
    std::atomic<uint64_t> insns{0};          // IOSUSER_STATS: guest instructions run by this task
    std::atomic<bool> gl_used{false};        // made a guest GL call (main.cpp gles_service): experimental 120 Hz cap
    std::atomic<int> pace_hz{-1};            // 120 Hz cap for this task's GL presents: -1 not decided yet, 0 none
    std::atomic<uint64_t> pace_due_ns{0};    // earliest steady-clock time of its next present (main.cpp gles_service)
    bool zombie = false;                     // all threads gone, waiting for wait4 (under Ipc::mu)
    bool reaped = false;
    uint32_t p_dirty = 0;                    // xnu proc p_dirty (P_DIRTY_* bits), proc_info DIRTYCONTROL / TERMINATE (under Ipc::mu)
    int exit_code = 0;
    int wait_status = 0;                     // wait4 status word
    uint32_t umask = 022;
    std::string cwd = "/";
    std::string chroot_root;   // chroot(2): guest path that is this task's "/" ("" = the real root); see Vfs::set_thread_root
    FdTable fds;
    // bsdthread_register
    uint32_t threadstart = 0, wqthread = 0, pthsize = 0;
    bool wq_fineprio = false;   // iOS 8 pthread kext ABI: thread requests carry a pthread_priority_t (kern/workq.cpp)
    uint32_t targconc = 0, dispatchqueue_offset = 0;   // bsdthread_register: targetconc_ptr, dispatchqueue_offset
    // signals
    SigAction sig[32];
    uint32_t sigpending = 0;                 // bit (sig - 1), under Ipc::mu
    SigInfoRec siginfo[32];                  // info of the pending (or last posted) signal, by sig
    // workqueue
    bool wq_open = false;
    std::deque<std::pair<uint32_t, int>> wq_items;   // (item, prio)
    struct WqKeventBatch { int kqfd; uint64_t kq_id; std::vector<uint8_t> raw; };
    std::deque<WqKeventBatch> wq_kevents;            // iOS 13 kevent_qos/kevent_id batches
    int wq_kqfd = -1;                                // implicit workq kqueue host fd (kevent_qos fd=-1)
    bool wq_kq_pump = false;                         // host pump thread running for wq_kqfd
    std::map<uint64_t, int> id_kqfd;                 // dynamic kqueues for kevent_id (workloop id -> host kqfd)
    int wq_idle = 0, wq_threads = 0;
    // Jit of an exited thread per exclusive-monitor slot, reused by the next thread created on
    // that slot (same address space only): a fresh Jit costs a 128 MB code-cache icache flush
    // plus recompiling everything the thread runs. Under Kernel::threads_mu.
    std::vector<std::pair<mem::GuestMem*, std::unique_ptr<cpu::Cpu>>> spare_cpu;
    // Pages of `mem` any Jit of this task translated (Kernel::invalidate filter). code_filter_off: a
    // Cpu of this task does not mark them, so every range is invalidated.
    cpu::CodePages code_pages;
    std::atomic<bool> code_filter_off{false};
    // itimer (ITIMER_REAL)
    uint64_t itimer_deadline_ns = 0, itimer_interval_ns = 0;
    uint64_t start_ns = 0;
};

// Mach thread_create (iOS 3): the thread exists suspended until thread_resume; thread_set_state
// fills its registers meanwhile. Its host thread waits on this before entering the guest.
struct PendingStart {
    std::mutex mu;
    std::condition_variable cv;
    bool resumed = false;
    uint32_t st[17] = {};   // ARM_THREAD_STATE: r0-r12, sp, lr, pc, cpsr
};

struct Thread {
    Task* task = nullptr;
    std::shared_ptr<PendingStart> pending;   // set while created suspended (thread_create)
    uint64_t tid = 0;
    size_t slot = 0;                         // exclusive monitor slot
    bool own_slot = false;                   // slot not shared with another thread (Jit reusable)
    std::unique_ptr<cpu::Cpu> cpu;
    ipc::PortRef port;                       // thread kobject port
    std::thread host;
    pthread_t hthread{};                   // host thread (for interrupting blocked syscalls)
    std::atomic<bool> kicked{false};
    uint32_t sigmask = 0;
    bool assumed_id = false;                 // settid: per-thread override identity (xnu UT_SETUID)
    uint32_t tid_uid = 0, tid_gid = 0;       // that identity (gettid)
    uint32_t sigpend_thr = 0;                // signals aimed at this thread only (pthread_kill, faults)
    uint32_t alt_sp = 0, alt_size = 0, alt_flags = 4;   // sigaltstack (flags 4 = SS_DISABLE)
    int suspend_count = 0;                   // thread_suspend / thread_resume (under Ipc::mu)
    uint8_t holds = 0;                       // task-level holds counted in suspend_count: 1 job-control stop, 2 pid_suspend
    int fault_sig = 0;                       // fault recorded by on_fault, delivered after the Jit halts
    SigInfoRec fault;
    bool has_restore = false;                // sigsuspend: the frame saves this mask instead
    uint32_t restore_mask = 0;
    bool main = false;
    bool wq = false;                         // workqueue thread
    uint32_t wq_self = 0, wq_stack = 0, wq_kport = 0;
    int wq_cur_kqfd = -1;                    // kqfd currently being serviced by this workloop/kevent thread
    bool port_dies = false;                  // thread_terminate (Mach): destroy the thread port at exit (holders get dead names)
    uint32_t stk_lo = 0, stk_hi = 0;         // kernel-allocated stack block [lo, hi) (bsdthread_create / workq)
    bool terminate = false;                  // leave the run loop for good (bsdthread_terminate, exec, wq retire)
    bool exec_pending = false;               // exec: reload regs from exec_ctx and run again
    cpu::Context exec_ctx;
    std::atomic<bool> done{false};
    // Debug: the syscall this thread is in (0 = none), with its entry registers (dump_threads).
    std::atomic<bool> gated{false};          // parked at the fork gate (Kernel::fork_gate_wait)
    std::atomic<int32_t> in_sys{0};      // kInSysGles: in a guest GL call (main.cpp gles_service)
    uint32_t sys_r[8] = {}, sys_pc = 0, sys_lr = 0, sys_r7 = 0;
    uint64_t sys_fp64 = 0, sys_lr64 = 0;   // arm64: x29/x30 at syscall entry (thread dump frame chain)
    uint32_t qos_epoch = 0;                  // R5b: kern::qos::g_epoch this thread last checked (owner only)
    bool qos_raised = false;                 // R5b: this host thread is user-interactive (never lowered)
    bool qos_lowered = false;                // R5c: this host thread is at utility (a system daemon; kern/qos.h)
#ifdef IOS_USER_COOPERATIVE
    // ios-web scheduler (web/sched/SCHED-SEAMS.md): control block, entry registers
    // for a syscall restart, state kept across restarts, slice end requests.
    sched::GThread* g = nullptr;
    cpu::Context entry;
    sched::RestartState restart;
    bool park_req = false, yield_req = false;
    std::function<void()> coop_setup;   // create_thread's setup, run at the first slice (as native)
#endif
};

}  // namespace kern
