#include "cpu/dynarmic_a32.h"
#include "kern/yield.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unistd.h>
#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#endif

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "mem/guest_mem.h"
#include "kern/stats.h"
#include "host/perf.h"

namespace cpu {

class ExclusiveMonitorHandle {
public:
    explicit ExclusiveMonitorHandle(size_t n) : m(n) {}
    Dynarmic::ExclusiveMonitor m;
};
std::shared_ptr<ExclusiveMonitorHandle> make_exclusive_monitor(size_t slots) { return std::make_shared<ExclusiveMonitorHandle>(slots); }

// One process-wide monitor with globally unique processor ids, so code can be shared across tasks.
static constexpr size_t kGlobalProcs = 2048;
static ExclusiveMonitorHandle& global_monitor() { static ExclusiveMonitorHandle h(kGlobalProcs); return h; }
static std::mutex g_slot_mu;
static std::vector<bool> g_slot_used(kGlobalProcs);
static size_t alloc_gslot() {
    std::lock_guard<std::mutex> g(g_slot_mu);
    for (size_t i = 0; i < kGlobalProcs; i++) if (!g_slot_used[i]) { g_slot_used[i] = true; return i; }
    fprintf(stderr, "[cpu] out of exclusive-monitor slots\n"); abort();
}
static void free_gslot(size_t i) { std::lock_guard<std::mutex> g(g_slot_mu); g_slot_used[i] = false; }
// S1: SIGILL in JIT code (seen once: Mac default build, faulting word in memory was a valid LDR, ESR EC 0,
// i.e. the core fetched stale icache contents). Log the PC and the word memory holds there, flush that
// line from the icache and retry the instruction once. A retry that runs on proves a missing icache flush;
// a second SIGILL at the same PC falls through to the default action (crash report as before).
// PURPLISH_SIGILL_RETRY / IOSUSER_SIGILL_RETRY=0: log only, then crash (both SIGILL and SIGTRAP below).
// Root cause addressed in the dynarmic patch (Emit flushes a new block before RelinkForDescriptor publishes
// it); this handler stays as the tripwire: a "[jit] SIGILL/SIGTRAP ... retrying" line means it happened again.
#if defined(__APPLE__) && defined(__aarch64__)
static std::atomic<uint64_t> g_sigill_last_pc{0};
static bool g_sigill_retry = true;
// SIGTRAP (phone, same class): dynarmic ends every block with BRK #0 after its terminal, whose last word is a
// relocation NOP that Link() patches to `B return_to_dispatcher`. A core that runs the block through stale
// icache lines sees the NOP and falls into the BRK. Handled only when memory now holds BRK #0 at pc and a B
// just before it (the patched relocation): resume at pc-4 after flushing. Anything else: default action.
static void sigill_handler(int sig, siginfo_t*, void* uc_) {
    auto* uc = static_cast<ucontext_t*>(uc_);
    uint64_t pc = uc->uc_mcontext->__ss.__pc;
    const uint32_t word = *reinterpret_cast<const volatile uint32_t*>(pc);
    bool recoverable = g_sigill_retry;
    uint32_t prev = 0;
    if (sig == SIGTRAP) {
        prev = *reinterpret_cast<const volatile uint32_t*>(pc - 4);
        recoverable = recoverable && word == 0xd4200000u && (prev & 0xfc000000u) == 0x14000000u;
    }
    const bool again = g_sigill_last_pc.exchange(pc) == pc;
    char nm[64] = {0};
    pthread_getname_np(pthread_self(), nm, sizeof nm);
    char b[320];
    int n = snprintf(b, sizeof b, "[jit] %s at host pc %#llx (memory holds %08x, before it %08x) thread %s lr %#llx x0 %#llx x17 %#llx: %s\n",
                     sig == SIGTRAP ? "SIGTRAP" : "SIGILL", (unsigned long long)pc, word, prev, nm,
                     (unsigned long long)uc->uc_mcontext->__ss.__lr, (unsigned long long)uc->uc_mcontext->__ss.__x[0],
                     (unsigned long long)uc->uc_mcontext->__ss.__x[17],
                     again || !recoverable ? "fatal" : "stale icache: line flushed, retrying once");
    if (n > 0) write(2, b, (size_t)std::min(n, (int)sizeof b - 1));
    if (again || !recoverable) {
        signal(sig, SIG_DFL);   // returning re-executes the instruction: default action, crash report
        return;
    }
    if (sig == SIGTRAP) uc->uc_mcontext->__ss.__pc = pc -= 4;   // re-run the patched relocation (the B)
    sys_icache_invalidate(reinterpret_cast<void*>(pc & ~uint64_t(63)), 128);
}
static void install_sigill_handler() {
    static const bool once = [] {
        const char* e = getenv("PURPLISH_SIGILL_RETRY");
        if (!e) e = getenv("IOSUSER_SIGILL_RETRY");
        g_sigill_retry = !e || atoi(e) != 0;
        struct sigaction sa{};
        sa.sa_sigaction = sigill_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGILL, &sa, nullptr);
        sigaction(SIGTRAP, &sa, nullptr);
        return true;
    }();
    (void)once;
}
#else
static void install_sigill_handler() {}
#endif

static std::atomic<uint32_t> g_sc_lo{0}, g_sc_hi{0};
void set_shared_code_range(uint32_t lo, uint32_t hi) { g_sc_lo = lo; g_sc_hi = hi; }
static std::atomic<uint32_t> g_dl_lo{0}, g_dl_hi{0};
void set_shared_dyld_range(uint32_t lo, uint32_t hi) { g_dl_lo = lo; g_dl_hi = hi; }
static std::atomic<uint32_t> g_sc_gen{0};
void reset_shared_code() { g_sc_gen++; }

static GuestServiceFn g_guest_service = nullptr;
void set_guest_service(GuestServiceFn fn) { g_guest_service = fn; }
GuestServiceFn guest_service() { return g_guest_service; }

static GuestServiceFn g_metal_service = nullptr;
void set_metal_service(GuestServiceFn fn) { g_metal_service = fn; }
GuestServiceFn metal_service() { return g_metal_service; }

// JIT code pool pressure (dynarmic address_space.cpp; the pool is cpu/dual_map.cpp).
extern "C" size_t dynarmic_jit_reclaim(size_t want);
#ifdef OAKNUT_DUAL_MAP
extern "C" bool purplish_jit_pool_usage(size_t* live, size_t* high_water, size_t* size);   // cpu/dual_map.cpp
extern "C" bool purplish_jit_pool_relax(void);                                            // cpu/dual_map.cpp
#else
static bool purplish_jit_pool_usage(size_t*, size_t*, size_t*) { return false; }
static bool purplish_jit_pool_relax() { return false; }
#endif
// The pool cannot supply code memory however long we wait (everything left is in use by running code):
// a logged, controlled end of the run instead of an uncaught bad_alloc.
extern "C" bool ios_user_fatal_ui(void);                     // native/main.cpp (weak default), host app overrides
extern "C" void ios_user_fatal_hook(int code, const char* why);
[[noreturn]] static void code_pool_exhausted(const char* what) {
    size_t live = 0, hw = 0, size = 0;
    purplish_jit_pool_usage(&live, &hw, &size);
    fprintf(stderr, "ios-user: JIT code pool exhausted (%s; live %zu MB, high-water %zu MB of %zu MB); "
                    "raise IOSUSER_JIT_POOL_MB (iPhone app: Settings > Graphics > JIT Cache). Exiting.\n", what, live >> 20, hw >> 20, size >> 20);
    fflush(stderr);
    if (ios_user_fatal_ui()) ios_user_fatal_hook(4, "out of JIT cache");   // host app: shows it, does not return
    _exit(4);
}
static PoolVictimFn g_pool_victim = nullptr;
void set_pool_victim(PoolVictimFn fn) { g_pool_victim = fn; }
// When the last JIT-cache kill happened (steady_clock ticks; 0 = never): one kill per window for all threads.
static std::atomic<std::chrono::steady_clock::rep> g_last_pool_kill{0};
// Waits for code memory: reclaim idle task spaces, back off. again() returns false once `limit` has
// passed without code memory (the caller gives up). A zero limit (running thread): after 2 s kill a suspended
// (background) guest app if there is one, after 30 s any app (the kernel picks the biggest), and wait again; with
// no app left, lift the governor's red limit (given-back pages may be used) and wait once more; only then does the
// run end.
struct CodeMemoryWait {
    std::chrono::steady_clock::time_point since{};
    std::chrono::steady_clock::time_point next_bg_try{};
    unsigned n = 0;
    bool again(const char* what, std::chrono::seconds limit = std::chrono::seconds(0)) {
        auto now = std::chrono::steady_clock::now();
        if (n++ == 0) since = now;
        else if (!limit.count() && g_pool_victim && now - since > std::chrono::seconds(2) &&
                 now - since <= std::chrono::seconds(30) && now >= next_bg_try) {
            next_bg_try = now + std::chrono::seconds(1);   // the kernel scan takes ipc.mu: at most once a second
            const auto last = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(g_last_pool_kill.load()));
            if (g_last_pool_kill.load() != 0 && last > since) {
                since = last;   // another thread already killed a task during this wait
            } else if (g_pool_victim(true)) {
                g_last_pool_kill.store(now.time_since_epoch().count());
                since = now;    // a background app went: give its code memory a fresh window
            }
        } else if (now - since > (limit.count() ? limit : std::chrono::seconds(30))) {
            if (limit.count()) return false;
            const auto last = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(g_last_pool_kill.load()));
            if (g_last_pool_kill.load() != 0 && last > since) {
                since = last;   // another thread already killed a task during this wait: give that a full window
            } else if (g_pool_victim && g_pool_victim(false)) {
                g_last_pool_kill.store(now.time_since_epoch().count());
                since = now;
            } else if (purplish_jit_pool_relax()) {
                since = now;    // no app left: the governor's red limit is lifted, wait once more
            } else {
                code_pool_exhausted(what);
            }
        }
        uint64_t pt = perf::wait_begin(perf::kKeyLabel | perf::kLabelJitPool);   // [jank-thr] wait "jit_pool_wait"
        dynarmic_jit_reclaim(16u << 20);
        kern::yield::block_begin();
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(20u, 1u + n)));
        kern::yield::block_end();
        perf::wait_end(pt);
        return true;
    }
};

void code_memory_wait(unsigned& n, int64_t& since_ticks, const char* what) {
    CodeMemoryWait w;
    w.n = n;
    w.since = std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(since_ticks));
    w.again(what);
    n = w.n;
    since_ticks = w.since.time_since_epoch().count();
}

namespace {

using namespace Dynarmic;
using A32::CoprocReg;

// cp15: only what user mode touches. c13/c0/3 = TPIDRURO (thread pointer, read-only for EL0),
// c7 barrier ops: DMB/DSB (old ARMv6 style) are host fences, the rest (ISB, cache ops) no-ops.
class Cp15 final : public A32::Coprocessor {
public:
    mem::GuestMem* mem = nullptr;
    static inline mem::GuestMem* (*cur_mem_fn)() = nullptr;   // set once sharing is on: the running Cpu's memory
    static uint64_t nop(void*, uint32_t, uint32_t) { return 0; }
    // c7,c10,5 (DMB) / c7,c10,4 (DSB): guest threads run in parallel on a weakly ordered host,
    // so these have to be real barriers.
    static uint64_t fence(void*, uint32_t, uint32_t) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return 0; }
    // mcr p15, 3, Rt, c15, c15, 0: guest service call (GL). user_arg = this Cp15.
    static uint64_t guest_service(void* self, uint32_t rt, uint32_t) {
        auto* c = static_cast<Cp15*>(self);
        mem::GuestMem* gm = cur_mem_fn ? cur_mem_fn() : c->mem;
        if (g_guest_service && gm) g_guest_service(*gm, rt);
        return 0;
    }

    std::optional<Callback> CompileInternalOperation(bool, unsigned, CoprocReg, CoprocReg, CoprocReg, unsigned) override { return std::nullopt; }
    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1, CoprocReg CRn, CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == CoprocReg::C7 && CRm == CoprocReg::C10 && (opc2 == 4 || opc2 == 5))
            return Callback{&fence, std::nullopt};
        if (!two && opc1 == 0 && CRn == CoprocReg::C7) return Callback{&nop, std::nullopt};
        if (!two && opc1 == 3 && CRn == CoprocReg::C15 && CRm == CoprocReg::C15 && opc2 == 0)
            return Callback{&guest_service, static_cast<void*>(this)};
        if (!two && opc1 == 0 && CRn == CoprocReg::C13 && CRm == CoprocReg::C0 && opc2 == 2) return reinterpret_cast<uint32_t*>(2);   // state-relative TPIDRURW
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileSendTwoWords(bool, unsigned, CoprocReg) override { return std::monostate{}; }
    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1, CoprocReg CRn, CoprocReg CRm, unsigned opc2) override {
        if (!two && opc1 == 0 && CRn == CoprocReg::C13 && CRm == CoprocReg::C0) {
            if (opc2 == 3) return reinterpret_cast<uint32_t*>(1);   // state-relative TPIDRURO
            if (opc2 == 2) return reinterpret_cast<uint32_t*>(2);
        }
        fprintf(stderr, "[cpu] unhandled mrc p15 %u c%u c%u %u\n", opc1, (unsigned)CRn, (unsigned)CRm, opc2);
        return std::monostate{};
    }
    CallbackOrAccessTwoWords CompileGetTwoWords(bool, unsigned, CoprocReg) override { return std::monostate{}; }
    std::optional<Callback> CompileLoadWords(bool, bool, CoprocReg, std::optional<uint8_t>) override { return std::nullopt; }
    std::optional<Callback> CompileStoreWords(bool, bool, CoprocReg, std::optional<uint8_t>) override { return std::nullopt; }
};

class DynarmicA32;
thread_local DynarmicA32* g_cur = nullptr;   // the Cpu whose run() is executing on this host thread

// Code shared by all threads of a task (IOSUSER_JIT_SHARE): one dynarmic code cache per task, so
// callbacks are thread-agnostic and forward to the Cpu running on the calling host thread.
struct TaskShared;
std::mutex g_tasks_mu;
std::map<const mem::GuestMem*, std::weak_ptr<TaskShared>> g_tasks;

class DynarmicA32 final : public Cpu, public A32::UserCallbacks {
public:
    DynarmicA32(mem::GuestMem& m, bool trace, std::shared_ptr<ExclusiveMonitorHandle> mon, size_t slot)
        : mem_(m), trace_(trace), monitor_(std::move(mon)), slot_(slot), gslot_(alloc_gslot()) {
        install_sigill_handler();
        try {
            setup(m);
        } catch (...) {   // no code memory (bad_alloc): the destructor will not run
            free_gslot(gslot_);
            throw;
        }
    }
    void setup(mem::GuestMem& m);   // defined after TaskShared

    // --- Cpu ---
    ~DynarmicA32() override {
        if (getenv("IOSUSER_JIT_STATS")) { auto s = jit_->CodeStats(); fprintf(stderr, "[jit] cpu end: space %zu KB, %zu blocks\n", s.first >> 10, s.second); }
        global_monitor().m.ClearProcessor(gslot_); free_gslot(gslot_); }
    void run() override {
        CodeMemoryWait wait;
        while (!stop_) {
            g_cur = this;
            if (sc_on_.load(std::memory_order_relaxed) && mem_.sc_private.load(std::memory_order_relaxed)) drop_shared_code();
            HaltReason hr = jit_->Run();
            if (stop_) break;
            if (Has(hr, HaltReason::UserDefined1)) break;
            if (Has(hr, HaltReason::CodeMemoryLow)) {
                // No code memory for the next block: out of Run() (so this task's space can be reclaimed
                // once its other threads are idle too), wait, retry the same guest PC.
                wait.again("running thread");
                continue;
            }
            wait.n = 0;
            // CacheInvalidation etc.: just continue.
        }
    }
    void halt() override { stop_ = true; jit_->HaltExecution(); }
    uint32_t reg(int i) const override { return jit_->Regs()[i]; }
    void set_reg(int i, uint32_t v) override { jit_->Regs()[i] = v; }
    uint32_t cpsr() const override { return jit_->Cpsr(); }
    void set_cpsr(uint32_t v) override { jit_->SetCpsr(v); }
    void set_tls(uint32_t v) override { jit_->Tpidrro() = v; }
    uint32_t tls() const override { return jit_->Tpidrro(); }
    void invalidate(uint32_t a, uint32_t len) override { jit_->InvalidateCacheRange(a, len); }
    bool tracks_code_pages() const override { return true; }   // MemoryReadCode marks code_pages
    void clear_cache() override {
        jit_->ClearCache(); jit_->ClearExclusiveState();
        // exec in place: the new image has unpatched shared-cache code again (GuestMem::clear).
        if (sc_space_ && !sc_on_ && !mem_.sc_private.load()) {
            jit_->SetSharedCodeRange(sc_space_, g_sc_lo, g_sc_hi, g_dl_lo, g_dl_hi);
            sc_on_ = true;
        }
    }
    // The task's shared-cache code changed (GuestMem::sc_private): translate it privately from now on.
    // Safe from other threads (the range lives in the task's space; ClearCache locks and halts).
    void drop_shared_code() override {
        if (!sc_on_.exchange(false)) return;
        jit_->SetSharedCodeRange(sc_space_, 0, 0);
        jit_->ClearCache();   // private blocks may link into shared-cache blocks
    }
    void save(Context& c) const override {
        for (int i = 0; i < 16; i++) c.r[i] = jit_->Regs()[i];
        for (int i = 0; i < 64; i++) c.ext[i] = jit_->ExtRegs()[i];
        c.cpsr = jit_->Cpsr();
        c.fpscr = jit_->Fpscr();
        c.tls = jit_->Tpidrro();
    }
    void load(const Context& c) override {
        for (int i = 0; i < 16; i++) jit_->Regs()[i] = c.r[i];
        for (int i = 0; i < 64; i++) jit_->ExtRegs()[i] = c.ext[i];
        jit_->SetCpsr(c.cpsr);
        jit_->SetFpscr(c.fpscr);
        jit_->Tpidrro() = c.tls;
    }
    void resume() override { stop_ = false; }

    // --- dynarmic callbacks ---
    template <typename T>
    T rd(uint32_t a) {
        T v{};
        if (mem_.read(a, &v, sizeof(T))) return v;
        uint64_t o = 0;
        if (on_unmapped_read && on_unmapped_read(a, (int)sizeof(T), o)) return (T)o;
        fault(a, "read");
        return 0;
    }
    template <typename T>
    void wr(uint32_t a, T v) {
        const bool was_sc = mem_.sc_private.load(std::memory_order_relaxed);
        if (!mem_.write(a, &v, sizeof(T))) fault(a, "write");
        if (!was_sc && sc_on_.load(std::memory_order_relaxed) && mem_.sc_private.load(std::memory_order_relaxed))
            fprintf(stderr, "[jit] shared-cache store at 0x%08x by pc=0x%08x lr=0x%08x\n", a, jit_->Regs()[15], jit_->Regs()[14]);
        // A store just made this task's shared-cache code private: stop before running more of it
        // (run() drops the shared space; Kernel::invalidate does it for the other threads).
        if (sc_on_.load(std::memory_order_relaxed) && mem_.sc_private.load(std::memory_order_relaxed)) jit_->HaltExecution(HaltReason::CacheInvalidation);
    }
    void fault(uint32_t a, const char* kind) {
        if (stop_) return;  // already stopping: only report the first fault
        fault_addr = a;
        fault_write = kind[0] != 'r';
        fprintf(stderr, "[cpu] unmapped %s at 0x%08x (pc=0x%08x lr=0x%08x)\n", kind, a, jit_->Regs()[15], jit_->Regs()[14]);
        if (on_fault) on_fault(jit_->Regs()[15], kind);
    }

    std::optional<uint32_t> MemoryReadCode(uint32_t a) override {
        if (stats::on) stats::code_reads.fetch_add(1, std::memory_order_relaxed);
        if (code_pages) code_pages->mark(a);   // before the read (cpu.h CodePages: race with invalidate)
        if (!mem_.is_mapped(a)) return std::nullopt;
        uint32_t v;
#ifdef IOSUSER_SOFTMEM
        mem_.read(a, &v, 4);
#else
        memcpy(&v, mem_.ptr(a), 4);
#endif
        return v;
    }
    uint8_t MemoryRead8(uint32_t a) override { return rd<uint8_t>(a); }
    uint16_t MemoryRead16(uint32_t a) override { return rd<uint16_t>(a); }
    uint32_t MemoryRead32(uint32_t a) override { return rd<uint32_t>(a); }
    uint64_t MemoryRead64(uint32_t a) override { return rd<uint64_t>(a); }
    void MemoryWrite8(uint32_t a, uint8_t v) override { wr(a, v); }
    void MemoryWrite16(uint32_t a, uint16_t v) override { wr(a, v); }
    void MemoryWrite32(uint32_t a, uint32_t v) override { wr(a, v); }
    void MemoryWrite64(uint32_t a, uint64_t v) override { wr(a, v); }

    template <typename T>
    bool cas(uint32_t a, T v, T expected) {
        if (!mem_.is_mapped(a)) { fault(a, "exclusive write"); return false; }
#ifdef IOSUSER_SOFTMEM
        T* p = (T*)mem_.page_ptr(a, true);   // breaks COW first
#else
        T* p = (T*)mem_.ptr(a);
#endif
        return __atomic_compare_exchange_n(p, &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    bool MemoryWriteExclusive8(uint32_t a, uint8_t v, uint8_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive16(uint32_t a, uint16_t v, uint16_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive32(uint32_t a, uint32_t v, uint32_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive64(uint32_t a, uint64_t v, uint64_t e) override { return cas(a, v, e); }

    void InterpreterFallback(uint32_t pc, size_t n) override {
        fprintf(stderr, "[cpu] interpreter fallback pc=0x%08x n=%zu insn=%08x thumb=%d\n", pc, n, mem_.r32(pc), (jit_->Cpsr() >> 5) & 1);
        if (on_fault) on_fault(pc, "interpreter fallback");
    }
    void CallSVC(uint32_t imm) override {
        svc_count++;
        if (stats::on) stats::svc.fetch_add(1, std::memory_order_relaxed);
        if (on_svc) on_svc(imm);
    }
    // SVC from the cross-task shared-cache space (TaskShared::from_shared_cache): the host stack holds
    // no return address into this task's private code, so the private space may be reclaimed while the
    // SVC blocks (mach_msg, kevent, psynch waits: most idle threads sit here).
    void CallSVCFromSharedCode(uint32_t imm) {
        jit_->ParkInSharedCode();
        CallSVC(imm);
        jit_->UnparkFromSharedCode();
    }
    void ExceptionRaised(uint32_t pc, A32::Exception e) override {
        // Hints that are harmless in usermode.
        switch (e) {
        case A32::Exception::Yield:
        case A32::Exception::PreloadData:
        case A32::Exception::PreloadDataWithIntentToWrite:
        case A32::Exception::PreloadInstruction:
        case A32::Exception::SendEvent:
        case A32::Exception::SendEventLocal:
        case A32::Exception::WaitForEvent:
        case A32::Exception::WaitForInterrupt:
            return;
        default:
            break;
        }
        bool thumb = (jit_->Cpsr() >> 5) & 1;
        // ARM-state VADDHN & co. arrive as Unpredictable (the iOS 6 camera's front-mirror loop).
        if ((e == A32::Exception::UndefinedInstruction || e == A32::Exception::DecodeError ||
             e == A32::Exception::UnpredictableInstruction) && emulate_asimd(pc, thumb)) return;
        uint32_t insn = thumb ? (uint32_t)(mem_.r32(pc & ~1u)) : mem_.r32(pc);
        fprintf(stderr, "[cpu] exception %d at pc=0x%08x thumb=%d bytes=%08x lr=0x%08x\n", (int)e, pc, thumb, insn, jit_->Regs()[14]);
        fault_addr = pc;
        if (on_fault) on_fault(pc, "exception");
    }
    // Advanced SIMD instructions dynarmic's A32 decoder leaves out, done here when they trap.
    // dynarmic has already set PC to the next instruction. Returns false if not handled.
    //   VADDHN / VRADDHN / VSUBHN / VRSUBHN  Dd = high half of each (Qn +/- Qm [+ round])
    //   (CoreGraphics' CGSColorMaskCopyARGB8888 uses VADDHN.I16.)
    bool emulate_asimd(uint32_t pc, bool thumb) {
        uint32_t a;
        if (thumb) {
            uint16_t h1 = 0, h2 = 0;
            if (!mem_.read(pc, &h1, 2) || !mem_.read(pc + 2, &h2, 2)) return false;
            if ((h1 & 0xef00) != 0xef00) return false;          // 111U 1111 ...
            a = 0xf2000000u | ((uint32_t)((h1 >> 12) & 1) << 24) | ((uint32_t)(h1 & 0xff) << 16) | h2;
        } else {
            if (!mem_.read(pc, &a, 4)) return false;
            if ((a & 0xfe000000u) != 0xf2000000u) return false;
        }
        if ((a & 0xfe800f10u) == 0xf2000510u) return emulate_vqrshl(a);
        uint32_t size = (a >> 20) & 3, opc = (a >> 8) & 0xf;
        if (!(a & (1u << 23)) || size == 3 || (a & 0x50) || (opc != 4 && opc != 6)) return false;
        bool u = (a >> 24) & 1, sub = opc == 6;
        uint32_t d = (((a >> 22) & 1) << 4) | ((a >> 12) & 0xf);
        uint32_t n = (((a >> 7) & 1) << 4) | ((a >> 16) & 0xf);
        uint32_t m = (((a >> 5) & 1) << 4) | (a & 0xf);
        if ((n & 1) || (m & 1)) return false;                    // Qn, Qm
        auto& x = jit_->ExtRegs();
        auto dreg = [&](uint32_t i) { return (uint64_t)x[2 * i] | ((uint64_t)x[2 * i + 1] << 32); };
        uint64_t qn[2] = {dreg(n), dreg(n + 1)}, qm[2] = {dreg(m), dreg(m + 1)};
        unsigned es = 8u << size, wide = 2 * es, count = 64 / es;
        uint64_t wmask = wide == 64 ? ~0ull : ((1ull << wide) - 1), out = 0;
        for (unsigned i = 0; i < count; i++) {
            unsigned bit = i * wide;
            uint64_t vn = (qn[bit / 64] >> (bit % 64)) & wmask, vm = (qm[bit / 64] >> (bit % 64)) & wmask;
            uint64_t r = sub ? vn - vm : vn + vm;
            if (u) r += 1ull << (es - 1);                         // rounding forms
            r = ((r & wmask) >> es) & ((1ull << es) - 1);
            out |= r << (i * es);
        }
        x[2 * d] = (uint32_t)out;
        x[2 * d + 1] = (uint32_t)(out >> 32);
        return true;
    }
    // VQRSHL.{S,U}<size> Vd, Vm, Vn: each Vm element shifted by the signed low byte of the Vn
    // element (right shifts round), saturated to the element size; saturation sets FPSCR.QC.
    // (iOS 6 ImageIO's JPEG IDCT uses VQRSHL.S16.)
    bool emulate_vqrshl(uint32_t a) {
        bool u = (a >> 24) & 1, q = (a >> 6) & 1;
        uint32_t size = (a >> 20) & 3;
        uint32_t d = (((a >> 22) & 1) << 4) | ((a >> 12) & 0xf);
        uint32_t n = (((a >> 7) & 1) << 4) | ((a >> 16) & 0xf);
        uint32_t m = (((a >> 5) & 1) << 4) | (a & 0xf);
        if (q && ((d | n | m) & 1)) return false;
        auto& x = jit_->ExtRegs();
        auto dreg = [&](uint32_t i) { return (uint64_t)x[2 * i] | ((uint64_t)x[2 * i + 1] << 32); };
        unsigned es = 8u << size, count = 64 / es, regs = q ? 2 : 1;
        uint64_t emask = es == 64 ? ~0ull : ((1ull << es) - 1);
        __int128 hi = u ? (__int128)emask : (__int128)(emask >> 1), lo = u ? 0 : -(__int128)(emask >> 1) - 1;
        bool sat = false;
        uint64_t out[2] = {};
        for (unsigned r = 0; r < regs; r++) {
            uint64_t vn = dreg(n + r), vm = dreg(m + r);
            for (unsigned i = 0; i < count; i++) {
                uint64_t raw = (vm >> (i * es)) & emask;
                __int128 op = u ? (__int128)raw : (__int128)(int64_t)(raw << (64 - es)) >> (64 - es);
                int sh = (int8_t)(vn >> (i * es));
                __int128 res;
                if (sh >= 0) res = op == 0 ? 0 : sh >= (int)es ? (op < 0 ? lo - 1 : hi + 1) : op * ((__int128)1 << sh);
                else { int k = std::min(-sh, 100); res = (op + ((__int128)1 << (k - 1))) >> k; }
                if (res > hi) { res = hi; sat = true; }
                if (res < lo) { res = lo; sat = true; }
                out[r] |= ((uint64_t)res & emask) << (i * es);
            }
        }
        for (unsigned r = 0; r < regs; r++) { x[2 * (d + r)] = (uint32_t)out[r]; x[2 * (d + r) + 1] = (uint32_t)(out[r] >> 32); }
        if (sat) jit_->SetFpscr(jit_->Fpscr() | (1u << 27));
        return true;
    }
    // Called only with cycle counting on (IOSUSER_STATS): ticks = guest instructions since the
    // last call. dynarmic compares the remaining count as signed (<= 0 exits Run()), so the
    // budget must stay positive. With counting on, linked blocks test only the budget, not the
    // halt flag, so a small budget (about 1 ms of guest code) keeps halt()/kicks prompt; run()
    // simply re-enters Run() when the budget runs out.
    void AddTicks(uint64_t t) override {
        stats::insns.fetch_add(t, std::memory_order_relaxed);
        if (insn_sink) insn_sink->fetch_add(t, std::memory_order_relaxed);
    }
    uint64_t GetTicksRemaining() override { return stats::on ? 1000000ull : ~0ull; }

    static size_t cur_slot() { return g_cur->gslot_; }
    static mem::GuestMem* cur_mem() { return &g_cur->mem_; }
private:
    friend struct TaskShared;
    mem::GuestMem& mem_;
    bool trace_;
    std::atomic<bool> stop_{false};
    std::shared_ptr<ExclusiveMonitorHandle> monitor_;
    size_t slot_;
    size_t gslot_;
    std::shared_ptr<Cp15> cp15_;
    std::unique_ptr<A32::Jit> jit_;
    std::shared_ptr<TaskShared> task_;   // keeps the shared code cache alive
    std::shared_ptr<A32::Jit::SharedSpace> sc_space_;   // cross-task shared-cache space, if used
    std::atomic<bool> sc_on_{false};
};

struct TaskShared final : A32::UserCallbacks {
    std::shared_ptr<Cp15> cp15;
    std::shared_ptr<A32::Jit::SharedSpace> space;
    std::mutex mu;
    bool from_shared_cache = false;   // the callbacks of the cross-task shared-cache space

#define FWD(ret, name, params, args) ret name params override { return g_cur->name args; }
    FWD(std::optional<uint32_t>, MemoryReadCode, (uint32_t a), (a))
    FWD(uint8_t, MemoryRead8, (uint32_t a), (a))
    FWD(uint16_t, MemoryRead16, (uint32_t a), (a))
    FWD(uint32_t, MemoryRead32, (uint32_t a), (a))
    FWD(uint64_t, MemoryRead64, (uint32_t a), (a))
    FWD(void, MemoryWrite8, (uint32_t a, uint8_t v), (a, v))
    FWD(void, MemoryWrite16, (uint32_t a, uint16_t v), (a, v))
    FWD(void, MemoryWrite32, (uint32_t a, uint32_t v), (a, v))
    FWD(void, MemoryWrite64, (uint32_t a, uint64_t v), (a, v))
    FWD(bool, MemoryWriteExclusive8, (uint32_t a, uint8_t v, uint8_t e), (a, v, e))
    FWD(bool, MemoryWriteExclusive16, (uint32_t a, uint16_t v, uint16_t e), (a, v, e))
    FWD(bool, MemoryWriteExclusive32, (uint32_t a, uint32_t v, uint32_t e), (a, v, e))
    FWD(bool, MemoryWriteExclusive64, (uint32_t a, uint64_t v, uint64_t e), (a, v, e))
    FWD(void, InterpreterFallback, (uint32_t pc, size_t n), (pc, n))
    void CallSVC(uint32_t imm) override {
        if (from_shared_cache) g_cur->CallSVCFromSharedCode(imm);
        else g_cur->CallSVC(imm);
    }
    FWD(void, ExceptionRaised, (uint32_t pc, A32::Exception e), (pc, e))
    FWD(void, AddTicks, (uint64_t t), (t))
    FWD(uint64_t, GetTicksRemaining, (), ())
#undef FWD
};

// perf (host/perf.cpp): the shared-cache Jit, published once it exists, for purplish_jit_sc_blocks().
static std::atomic<A32::Jit*> g_sc_jit_stats{nullptr};

// A new thread's FPSCR. XNU gives 32-bit user threads DN|FZ ("RunFast": FPCR_DEFAULT_32 in arm64/proc_reg.h, the
// AArch32 view of the same default as the 32-bit kernels), not 0. It is also the ASIMD standard value, so NEON and
// VFP code no longer need an FPCR switch between them. Fork, signal and set_context paths still load the saved value.
// IOSUSER_FPSCR_DEFAULT=<hex>: override (0 = the old behaviour).
static uint32_t default_fpscr() {
    static const uint32_t v = [] { const char* e = getenv("IOSUSER_FPSCR_DEFAULT"); return e ? (uint32_t)strtoul(e, nullptr, 16) : 0x03000000u; }();
    return v;
}

// A new Jit (its space's first chunk comes from the pool): on exhaustion reclaim idle task spaces and
// retry for up to 10 s, then rethrow bad_alloc (make_dynarmic_a32 returns null: the kernel kills only
// the task that wanted the thread).
template <typename... A>
static std::unique_ptr<A32::Jit> new_jit(A&&... a) {
    CodeMemoryWait wait;
    for (;;) {
        try {
            auto j = std::make_unique<A32::Jit>(std::forward<A>(a)...);
            j->SetFpscr(default_fpscr());
            return j;
        } catch (const std::bad_alloc&) {
            if (!wait.again("new thread", std::chrono::seconds(10))) throw;
        }
    }
}

static bool share_enabled() {
    static const bool on = [] {
        // Default on everywhere. Per-thread code caches made every new guest thread recompile all the code it ran:
        // ~6-9 ms on its first pass through a cold path, long enough to open real lock-order races in guest code
        // (iOS 6/7 mediaserverd: a decode thread's first frame vs FigVisualContext's write lock, then an RPC-timeout
        // SIGKILL; native/tests/vxdtest README). Also ~1/3 less boot CPU. IOSUSER_JIT_SHARE=0 restores per-thread.
        const char* e = getenv("IOSUSER_JIT_SHARE");
        return !e || atoi(e) != 0;
    }();
    return on;
}

void DynarmicA32::setup(mem::GuestMem& m) {
    A32::UserConfig cfg;
    cfg.arch_version = A32::ArchVersion::v7;
#ifdef OAKNUT_DUAL_MAP
    // First chunk; the cache then grows by chunks of this size from the JIT pool (cpu/dual_map.cpp).
    // Each chunk starts with ~3 KB of helper copies; a block that would not fit (size estimated from
    // its IR) opens a new chunk, an oversized one if needed, so small chunks are safe.
    cfg.code_cache_size = 64u << 10;
#endif
    if (const char* e = getenv("IOSUSER_JIT_CACHE_MB")) cfg.code_cache_size = (size_t)atol(e) << 20;
    if (const char* e = getenv("IOSUSER_JIT_CACHE_KB")) cfg.code_cache_size = (size_t)atol(e) << 10;
#ifdef IOSUSER_SOFTMEM
    const bool use_pt = true;   // soft-table memory has no flat mapping: page-table mode only (IOSUSER_PT ignored)
#else
    static const bool use_pt = [] { const char* e = getenv("IOSUSER_PT"); return e && atoi(e) != 0; }();
#endif
    if (use_pt) {
        // Page-table mode: [entry + guest address], entry null = unmapped (falls back to the callbacks).
        cfg.page_table = (std::array<uint8_t*, 1u << 20>*)m.page_table();
#ifdef IOSUSER_SOFTMEM
        // entry = host address of the 4K guest page | flags; flags are masked off on loads, bit 0 (NOWRITE) sends stores to the callbacks.
        cfg.absolute_offset_page_table = false;
        cfg.page_table_pointer_mask_bits = 12;
#else
        cfg.absolute_offset_page_table = true;
#endif
        cfg.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        cfg.only_detect_misalignment_via_page_table_on_page_boundary = true;
    }
#ifndef IOSUSER_SOFTMEM
    else {
        cfg.fastmem_pointer = (uintptr_t)m.base();
        cfg.recompile_on_fastmem_failure = true;
    }
#endif
    cfg.global_monitor = &global_monitor().m;
    cfg.processor_id = gslot_;
    cfg.enable_cycle_counting = stats::on;   // IOSUSER_STATS: count guest instructions (AddTicks)
    cfg.define_unpredictable_behaviour = true;
    cp15_ = std::make_shared<Cp15>();
    cp15_->mem = &m;
    Cp15::cur_mem_fn = &DynarmicA32::cur_mem;
    if (!share_enabled()) {
        cfg.callbacks = this;
        cfg.coprocessors[15] = cp15_;
        jit_ = new_jit(cfg);
        if (cfg.page_table) jit_->SetPageTable(cfg.page_table);
        return;
    }
    std::shared_ptr<TaskShared> ts;
    {
        std::lock_guard<std::mutex> g(g_tasks_mu);
        auto it = g_tasks.find(&m);
        if (it != g_tasks.end()) ts = it->second.lock();
        if (!ts) {
            ts = std::make_shared<TaskShared>();
            g_tasks[&m] = ts;
        }
    }
    std::lock_guard<std::mutex> g(ts->mu);
    task_ = ts;
    cfg.callbacks = ts.get();
    cfg.processor_id_fn = &DynarmicA32::cur_slot;
    if (!ts->space) {
        ts->cp15 = cp15_;
        cfg.coprocessors[15] = ts->cp15;
        jit_ = new_jit(cfg);
        if (cfg.page_table) jit_->SetPageTable(cfg.page_table);
        ts->space = jit_->GetSharedSpace();
    } else {
        cfg.coprocessors[15] = ts->cp15;
        jit_ = new_jit(cfg, ts->space);
        if (cfg.page_table) jit_->SetPageTable(cfg.page_table);
    }
#ifdef OAKNUT_DUAL_MAP
    // Cross-task sharing: shared-cache code (identical in every task) is translated once, into one global space.
    static const bool sc_on = [] { const char* e = getenv("IOSUSER_JIT_SC"); return !e || atoi(e) != 0; }();
    if (use_pt && sc_on && g_sc_hi) {
        static std::mutex sc_mu;
        static std::shared_ptr<A32::Jit::SharedSpace> sc_space;
        static std::unique_ptr<A32::Jit> sc_jit;
        static TaskShared sc_cb;
        static std::shared_ptr<Cp15> sc_cp15 = std::make_shared<Cp15>();
        static uint32_t sc_gen = 0;
        std::lock_guard<std::mutex> g2(sc_mu);
        if (sc_space && sc_gen != g_sc_gen.load()) {
            // Another shared cache since this space was filled (firmware switch): its blocks are another build's code,
            // and its config holds the previous boot's page table. The previous boot's tasks are gone, so nothing runs
            // in it now: drop it and build a new one below. (Jit::ClearCache would only take effect in sc_jit's own
            // Run, which never happens.)
            g_sc_jit_stats.store(nullptr, std::memory_order_release);
            sc_space.reset();
            sc_jit.reset();
            fprintf(stderr, "[jit] shared-cache JIT space dropped (new shared cache)\n");
        }
        sc_gen = g_sc_gen.load();
        if (!sc_space) {
            A32::UserConfig c = cfg;
            c.callbacks = &sc_cb;
            c.coprocessors[15] = sc_cp15;
            c.processor_id_fn = &DynarmicA32::cur_slot;
            c.code_cache_size = 4u << 20;
            sc_cb.from_shared_cache = true;
            sc_jit = new_jit(c);
            g_sc_jit_stats.store(sc_jit.get(), std::memory_order_release);
            sc_space = sc_jit->GetSharedSpace();
            // iOS 6 boot: ~285K shared-cache blocks a minute after the first frame. Pre-sizing the
            // block tables avoids rehash peaks (old and new bucket arrays coexist during a rehash).
            size_t reserve = 384u << 10;
            if (const char* e = getenv("IOSUSER_JIT_SC_RESERVE")) reserve = (size_t)atol(e);
            if (reserve) sc_jit->ReserveBlockTables(reserve);
        }
        sc_space_ = sc_space;
        if (!m.sc_private.load()) {   // else: a fork child of a task that patched shared-cache code
            jit_->SetSharedCodeRange(sc_space, g_sc_lo, g_sc_hi, g_dl_lo, g_dl_hi);
            sc_on_ = true;
        }
        if (getenv("IOSUSER_JIT_STATS")) { auto s = sc_jit->CodeStats(); fprintf(stderr, "[jit] new cpu; SC space %zu KB, %zu blocks\n", s.first >> 10, s.second); }
    }
#endif
}

}  // namespace

std::unique_ptr<Cpu> make_dynarmic_a32(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot) {
    try {
        return std::make_unique<DynarmicA32>(mem, trace, std::move(monitor), slot);
    } catch (const std::bad_alloc&) {
        size_t live = 0, hw = 0, size = 0;
        purplish_jit_pool_usage(&live, &hw, &size);
        fprintf(stderr, "[jit] no code memory for a new thread (pool live %zu MB, high-water %zu MB of %zu MB)\n", live >> 20, hw >> 20, size >> 20);
        return nullptr;
    }
}

}  // namespace cpu

// perf: blocks in the shared-cache JIT space (0 before it exists). Read without the space's lock (a
// statistic, never used for control); called only by the perf writer thread when IOSUSER_PERF is on.
extern "C" size_t purplish_jit_sc_blocks(void) {
    auto* j = cpu::g_sc_jit_stats.load(std::memory_order_acquire);
    return j ? j->CodeStats().second : 0;
}
