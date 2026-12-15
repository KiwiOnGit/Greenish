// arm64 guest threads (iPhone 5s, A7): dynarmic A64 JIT behind the cpu::Cpu interface (cpu/cpu.h).
//
// Guest addresses of a 64-bit task live in [4 GB, 8 GB) (kern/abi64.h): GuestMem offset = low 32 bits.
// Anything outside the window (PAGEZERO, the 64-bit commpage) goes to on_unmapped_read64 or faults.
// Memory goes through the callbacks for now (no page table / fastmem yet): correct first, fast later.
#include "cpu/dynarmic_a32.h"

#include <array>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include "mem/guest_mem.h"
#include "kern/stats.h"

namespace cpu {
namespace {

using namespace Dynarmic;

constexpr uint64_t kWin = 1ull << 32;   // 64-bit task window base (kern/abi64.h kBias)

// One monitor for every A64 Jit (64-bit tasks never share memory with an A32 Jit's monitor slots).
constexpr size_t kProcs = 2048;
ExclusiveMonitor& monitor64() { static ExclusiveMonitor m(kProcs); return m; }
std::mutex g_mu;
std::vector<bool> g_used(kProcs);
size_t alloc_slot() {
    std::lock_guard<std::mutex> g(g_mu);
    for (size_t i = 0; i < kProcs; i++) if (!g_used[i]) { g_used[i] = true; return i; }
    fprintf(stderr, "[cpu64] out of exclusive-monitor slots\n"); abort();
}
void free_slot(size_t i) { std::lock_guard<std::mutex> g(g_mu); g_used[i] = false; }

inline bool in_win(uint64_t va) { return (va >> 32) == 1; }

uint64_t g_sc64_lo = 0, g_sc64_hi = 0;
uint64_t g_dl64_lo = 0, g_dl64_hi = 0;   // dyld's text: translated in the same cross-task space
class DynarmicA64;
thread_local DynarmicA64* t_cur64 = nullptr;   // the Jit running on this host thread (shared-space callbacks)

class DynarmicA64 final : public Cpu, public A64::UserCallbacks {
public:
    DynarmicA64(mem::GuestMem& m, bool trace) : mem_(m), trace_(trace), slot_(alloc_slot()) {
        A64::UserConfig cfg;
        cfg.callbacks = this;
        cfg.processor_id = slot_;
        cfg.global_monitor = &monitor64();
        cfg.tpidrro_el0 = &tpidrro_;
        cfg.tpidr_el0 = &tpidr_;
        cfg.define_unpredictable_behaviour = true;
        cfg.enable_cycle_counting = false;
        cfg.wall_clock_cntpct = true;
        cfg.cntfrq_el0 = 24000000;                    // A7 timebase: 24 MHz
        cfg.dczid_el0 = 4;                            // dc zva block = 64 bytes
        // Debug: IOSUSER_PRECISE_FAULT=1 stops at the faulting instruction (a check after every access).
        static const bool precise = getenv("IOSUSER_PRECISE_FAULT") != nullptr;
        cfg.check_halt_on_memory_access = precise_ = precise;
        cfg.ctr_el0 = 0x8444c004;                     // 64-byte lines
#ifdef OAKNUT_DUAL_MAP
        // First chunk; the cache then grows by chunks of this size from the JIT pool (cpu/dual_map.cpp).
        // A fixed 64 MB per thread exhausted the iPhone's 384 MB pool after a few threads (~560 threads at Home).
        // With per-task spaces (default) a thread's own space holds only its prelude (~4 KB): one 16 KB page.
        // iOS 8 runs ~1000 threads at Home, so 64 KB each was 62 MB of the pool.
        cfg.code_cache_size = task64_on() ? 16u << 10 : 64u << 10;
#else
        cfg.code_cache_size = 64u << 20;
#endif
        if (const char* e = getenv("IOSUSER_JIT64_CACHE_MB")) cfg.code_cache_size = (size_t)atol(e) << 20;
        cfg.hook_hint_instructions = false;
        // Inline page table (IOSUSER_PT64=0: callbacks only). The task's 32-bit-indexed table (1M x 4K pages) serves the
        // window: the low 32 bits of a va are its offset, so the table is mirrored (silently_mirror_page_table) and
        // page_table_address_space_bits = 32. [0, GuestMem::kLow64) is never mapped in a 64-bit task, so NULL-page and
        // commpage (0xffffff80001fc000) accesses find a null entry and reach the callbacks with the full va.
        // The table is read from the Jit state on entry (A64JitState::page_table): shared code spaces stay task-agnostic.
        static const bool use_pt = [] { const char* e = getenv("IOSUSER_PT64"); return !e || atoi(e) != 0; }();
#ifdef IOSUSER_SOFTMEM
        // Soft-table memory only: flat memory's entries are base() + offset, which a 4 GB-biased va cannot use.
        if (use_pt) {
            cfg.page_table = (void**)m.page_table();
            cfg.page_table_address_space_bits = 32;
            cfg.silently_mirror_page_table = true;
            cfg.absolute_offset_page_table = false;
            cfg.page_table_pointer_mask_bits = 12;
            cfg.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
            cfg.only_detect_misalignment_via_page_table_on_page_boundary = true;
        }
#else
        (void)use_pt;
#endif
        jit_ = std::make_unique<A64::Jit>(cfg);
#ifdef OAKNUT_DUAL_MAP
        if (A64::Jit* sc = shared_jit(cfg); sc && !m.sc_private.load()) jit_->SetSharedCodeRange(*sc, g_sc64_lo, g_sc64_hi, g_dl64_lo, g_dl64_hi);
        base_cfg_ = cfg;
        bind_task_space(false);
#endif
    }
    static A64::Jit* shared_jit(const A64::UserConfig& base);
    static std::shared_ptr<A64::Jit> task_jit(mem::GuestMem& m, const A64::UserConfig& base, bool fresh);
    // Threads of one task share one code space (dual-map JIT only; IOSUSER_JIT_TASK64=0: one space per thread).
    // fresh: exec replaced the image, so start a new space (the old one holds the previous image's code).
    static bool task64_on() {
        static const bool on = [] { const char* e = getenv("IOSUSER_JIT_TASK64"); return !e || atoi(e) != 0; }();
        return on;
    }
    void bind_task_space(bool fresh) {
        if (!task64_on()) return;
        task_owner_ = task_jit(mem_, base_cfg_, fresh);
        jit_->SetTaskSpace(task_owner_.get());
    }
    static size_t cur_slot() { return t_cur64 ? t_cur64->slot_ : 0; }
    ~DynarmicA64() override { monitor64().ClearProcessor(slot_); free_slot(slot_); }

    // --- Cpu ---
    bool is64() const override { return true; }
    bool in_guest() const override { return in_run_.load(); }
    void run() override {
        while (!stop_) {
            in_run_ = true;
            t_cur64 = this;
            HaltReason hr = jit_->Run();
            in_run_ = false;
            if (stop_) break;
            if (Has(hr, HaltReason::UserDefined2) && sample_pid_ >= 0) { print_sample("run"); sample_pid_ = -1; }
            if (Has(hr, HaltReason::MemoryAbort) && pending_fault_) {   // precise mode: pc is the faulting instruction
                const char* kind = pending_fault_; pending_fault_ = nullptr;
                fprintf(stderr, "[cpu64] precise fault pc=0x%llx lr=0x%llx x0=0x%llx x1=0x%llx x2=0x%llx x8=0x%llx\n",
                        (unsigned long long)jit_->GetPC(), (unsigned long long)jit_->GetRegister(30), (unsigned long long)jit_->GetRegister(0),
                        (unsigned long long)jit_->GetRegister(1), (unsigned long long)jit_->GetRegister(2), (unsigned long long)jit_->GetRegister(8));
                if (on_fault) on_fault((uint32_t)jit_->GetPC(), kind);
                if (stop_) break;
            }
            if (Has(hr, HaltReason::UserDefined1)) break;
            if (Has(hr, HaltReason::CodeMemoryLow)) {   // no code memory for the next block: wait, retry the same PC
                code_memory_wait(cmw_n_, cmw_since_, "running thread");
                continue;
            }
            cmw_n_ = 0;
        }
    }
    void halt() override { stop_ = true; jit_->HaltExecution(); }
    void sample(int pid, uint64_t tid) override {
        sample_tid_ = tid; sample_pid_ = pid;
        if (!in_run_) { print_sample("blocked"); sample_pid_ = -1; return; }   // parked in a syscall/trap: registers are at rest
        jit_->HaltExecution(HaltReason::UserDefined2);
    }
    void print_sample(const char* how) {
        char b[512];
        int o = snprintf(b, sizeof b, "[pcsample] pid %d tid %llu %s pc=0x%llx lr=0x%llx x0=0x%llx x1=0x%llx bt:", sample_pid_.load(),
                         (unsigned long long)sample_tid_, how, (unsigned long long)jit_->GetPC(), (unsigned long long)jit_->GetRegister(30),
                         (unsigned long long)jit_->GetRegister(0), (unsigned long long)jit_->GetRegister(1));
        uint64_t fp = jit_->GetRegister(29);
        for (int i = 0; i < 14 && in_win(fp) && !(fp & 7) && o < (int)sizeof b - 24; i++) {
            uint64_t fr[2] = {};
            if (!mem_.is_mapped((uint32_t)fp) || !mem_.read((uint32_t)fp, fr, 16)) break;
            o += snprintf(b + o, sizeof b - o, " 0x%llx", (unsigned long long)fr[1]);
            if (fr[0] <= fp) break;
            fp = fr[0];
        }
        fprintf(stderr, "%s\n", b);
    }
    void resume() override { stop_ = false; }

    static int xmap(int i) {   // ARM32 register role -> A64 register (cpu.h)
        switch (i) {
        case 7: return 29;
        case 8: return 7;
        case 12: return 16;
        case 13: return 31;
        case 14: return 30;
        case 15: return 32;
        default: return i;
        }
    }
    uint64_t xreg(int i) const override {
        if (i == 31) return jit_->GetSP();
        if (i == 32) return jit_->GetPC();
        return jit_->GetRegister((size_t)i);
    }
    void set_xreg(int i, uint64_t v) override {
        if (i == 31) jit_->SetSP(v);
        else if (i == 32) jit_->SetPC(v);
        else jit_->SetRegister((size_t)i, v);
    }
    uint32_t reg(int i) const override { return (uint32_t)xreg(xmap(i)); }
    void set_reg(int i, uint32_t v) override {
        int x = xmap(i);
        // sp / lr / pc / fp hold addresses: put them back in the 64-bit window. Data registers zero-extend.
        bool addr = x >= 29;
        set_xreg(x, addr && v ? (kWin | v) : (uint64_t)v);
    }
    uint32_t cpsr() const override { return jit_->GetPstate() & 0xf0000000u; }   // NZCV sit where they do in CPSR
    void set_cpsr(uint32_t v) override { jit_->SetPstate((jit_->GetPstate() & ~0xf0000000u) | (v & 0xf0000000u)); }
    void set_tls(uint32_t v) override { tpidrro_ = v ? (kWin | v) : 0; }
    uint32_t tls() const override { return (uint32_t)tpidrro_; }
    void invalidate(uint32_t a, uint32_t len) override { jit_->InvalidateCacheRange(kWin | a, len); }
    void clear_cache() override {
        jit_->ClearCache();
        jit_->ClearExclusiveState();
#ifdef OAKNUT_DUAL_MAP
        if (task_owner_) bind_task_space(true);
#endif
    }
    void save(Context& c) const override {
        c.is64 = true;
        auto r = jit_->GetRegisters();
        for (int i = 0; i < 31; i++) c.a64.x[i] = r[(size_t)i];
        c.a64.sp = jit_->GetSP();
        c.a64.pc = jit_->GetPC();
        c.a64.pstate = jit_->GetPstate();
        c.a64.fpcr = jit_->GetFpcr();
        c.a64.fpsr = jit_->GetFpsr();
        auto v = jit_->GetVectors();
        for (int i = 0; i < 32; i++) { c.a64.v[2 * i] = v[(size_t)i][0]; c.a64.v[2 * i + 1] = v[(size_t)i][1]; }
        c.a64.tpidrro = tpidrro_;
    }
    void load(const Context& c) override {
        if (!c.is64) {   // a zeroed Context (thread reuse) or one built by ARM32-shaped code: map what it has
            std::array<uint64_t, 31> r{};
            for (int i = 0; i < 13; i++) r[(size_t)xmap(i)] = c.r[i];
            if (c.r[14]) r[30] = kWin | c.r[14];
            if (c.r[7]) r[29] = kWin | c.r[7];
            jit_->SetRegisters(r);
            jit_->SetSP(c.r[13] ? (kWin | c.r[13]) : 0);
            jit_->SetPC(c.r[15] ? (kWin | c.r[15]) : 0);
            jit_->SetPstate(c.cpsr & 0xf0000000u);
            jit_->SetFpcr(0); jit_->SetFpsr(0);
            jit_->SetVectors({});
            tpidrro_ = c.tls ? (kWin | c.tls) : 0;
            return;
        }
        std::array<uint64_t, 31> r{};
        for (int i = 0; i < 31; i++) r[(size_t)i] = c.a64.x[i];
        jit_->SetRegisters(r);
        jit_->SetSP(c.a64.sp);
        jit_->SetPC(c.a64.pc);
        jit_->SetPstate(c.a64.pstate);
        jit_->SetFpcr(c.a64.fpcr);
        jit_->SetFpsr(c.a64.fpsr);
        std::array<A64::Vector, 32> v{};
        for (int i = 0; i < 32; i++) v[(size_t)i] = {c.a64.v[2 * i], c.a64.v[2 * i + 1]};
        jit_->SetVectors(v);
        tpidrro_ = c.a64.tpidrro;
    }

    // --- memory callbacks ---
    template <typename T>
    T rd(uint64_t va) {
        T v{};
        if (in_win(va) && mem_.read((uint32_t)va, &v, sizeof(T))) return v;
        uint64_t o = 0;
        if (on_unmapped_read64 && on_unmapped_read64(va, (int)sizeof(T), o)) return (T)o;
        fault(va, "read");
        return T{};
    }
    template <typename T>
    void wr(uint64_t va, T v) {
        if (!in_win(va) || !mem_.write((uint32_t)va, &v, sizeof(T))) fault(va, "write");
    }
    template <typename T>
    bool cas(uint64_t va, T v, T expected) {
        if (!in_win(va) || !mem_.is_mapped((uint32_t)va)) { fault(va, "exclusive write"); return false; }
#ifdef IOSUSER_SOFTMEM
        T* p = (T*)mem_.page_ptr((uint32_t)va, true);
#else
        T* p = (T*)mem_.ptr((uint32_t)va);
#endif
        return __atomic_compare_exchange_n(p, &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    void fault(uint64_t va, const char* kind) {
        if (stop_) return;
        fault_addr = (uint32_t)va;
        fault_write = kind[0] != 'r';
        fprintf(stderr, "[cpu64] bad %s at 0x%llx (pc=0x%llx lr=0x%llx)\n", kind, (unsigned long long)va,
                (unsigned long long)jit_->GetPC(), (unsigned long long)jit_->GetRegister(30));
        if (precise_) { pending_fault_ = kind; jit_->HaltExecution(HaltReason::MemoryAbort); return; }
        if (on_fault) on_fault((uint32_t)jit_->GetPC(), kind);
    }

    std::optional<uint32_t> MemoryReadCode(uint64_t va) override {
        if (!in_win(va) || !mem_.is_mapped((uint32_t)va)) return std::nullopt;
        uint32_t v = 0;
        mem_.read((uint32_t)va, &v, 4);
        return v;
    }
    uint8_t MemoryRead8(uint64_t a) override { return rd<uint8_t>(a); }
    uint16_t MemoryRead16(uint64_t a) override { return rd<uint16_t>(a); }
    uint32_t MemoryRead32(uint64_t a) override { return rd<uint32_t>(a); }
    uint64_t MemoryRead64(uint64_t a) override { return rd<uint64_t>(a); }
    A64::Vector MemoryRead128(uint64_t a) override {
        // Aligned: one 16-byte host LDP (single-copy atomic with FEAT_LSE2, every Apple host core), since a guest LDP
        // pair is read through here (dynarmic A64 frontend) and objc_msgSend depends on it being atomic.
        if (!(a & 15) && in_win(a) && mem_.is_mapped((uint32_t)a)) {
#ifdef IOSUSER_SOFTMEM
            const uint8_t* p = mem_.page_ptr((uint32_t)a, false);
#else
            const uint8_t* p = mem_.ptr((uint32_t)a);
#endif
            if (p) {
                uint64_t lo, hi;
                asm volatile("ldp %0, %1, [%2]" : "=r"(lo), "=r"(hi) : "r"(p) : "memory");
                return {lo, hi};
            }
        }
        return {rd<uint64_t>(a), rd<uint64_t>(a + 8)};
    }
    void MemoryWrite8(uint64_t a, uint8_t v) override { wr(a, v); }
    void MemoryWrite16(uint64_t a, uint16_t v) override { wr(a, v); }
    void MemoryWrite32(uint64_t a, uint32_t v) override { wr(a, v); }
    void MemoryWrite64(uint64_t a, uint64_t v) override { wr(a, v); }
    void MemoryWrite128(uint64_t a, A64::Vector v) override {
        // Aligned: one 16-byte host STP (single-copy atomic, see MemoryRead128); guest STP pairs come through here.
        if (!(a & 15) && in_win(a) && mem_.is_mapped((uint32_t)a)) {
#ifdef IOSUSER_SOFTMEM
            std::lock_guard<std::recursive_mutex> g(mem_.mu);   // as GuestMem::write: fork must not share the frame under us
            uint8_t* p = mem_.page_ptr((uint32_t)a, true);       // breaks copy-on-write / write-protect like mem_.write
#else
            uint8_t* p = mem_.ptr((uint32_t)a);
#endif
            if (p) {
                asm volatile("stp %0, %1, [%2]" :: "r"(v[0]), "r"(v[1]), "r"(p) : "memory");
                return;
            }
        }
        wr(a, v[0]); wr(a + 8, v[1]);
    }
    bool MemoryWriteExclusive8(uint64_t a, uint8_t v, uint8_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive16(uint64_t a, uint16_t v, uint16_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive32(uint64_t a, uint32_t v, uint32_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive64(uint64_t a, uint64_t v, uint64_t e) override { return cas(a, v, e); }
    bool MemoryWriteExclusive128(uint64_t a, A64::Vector v, A64::Vector e) override {
        if (!in_win(a) || !mem_.is_mapped((uint32_t)a) || (a & 15)) { fault(a, "exclusive write"); return false; }
#ifdef IOSUSER_SOFTMEM
        unsigned __int128* p = (unsigned __int128*)mem_.page_ptr((uint32_t)a, true);   // 16-aligned: within one page
#else
        unsigned __int128* p = (unsigned __int128*)mem_.ptr((uint32_t)a);
#endif
        unsigned __int128 want = ((unsigned __int128)e[1] << 64) | e[0], nv = ((unsigned __int128)v[1] << 64) | v[0];
        return __atomic_compare_exchange_n(p, &want, nv, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }

    void InterpreterFallback(uint64_t pc, size_t n) override {
        uint32_t insn = 0;
        if (in_win(pc)) mem_.read((uint32_t)pc, &insn, 4);
        fprintf(stderr, "[cpu64] interpreter fallback pc=0x%llx n=%zu insn=%08x\n", (unsigned long long)pc, n, insn);
        fault_addr = (uint32_t)pc;
        if (on_fault) on_fault((uint32_t)pc, "interpreter fallback");
    }
    void CallSVC(uint32_t imm) override {
        svc_count++;
        if (stats::on) stats::svc.fetch_add(1, std::memory_order_relaxed);
        in_run_ = false;   // pcsample: registers are at rest while the syscall runs (and maybe blocks)
        if (imm == kSvcGuestService) {   // guest GL shim (arm64 slice): x0 = qemu_call_t VA
            if (GuestServiceFn fn = guest_service()) fn(mem_, (uint32_t)xreg(0));
            in_run_ = true;
            return;
        }
        if (imm == kSvcMetal) {   // native Metal bridge (GreenishMetal.bundle): x0 = GMetalCall VA
            if (GuestServiceFn fn = metal_service()) fn(mem_, (uint32_t)xreg(0));
            in_run_ = true;
            return;
        }
        if (on_svc) on_svc(imm);
        in_run_ = true;
    }
    void ExceptionRaised(uint64_t pc, A64::Exception e) override {
        switch (e) {
        case A64::Exception::Yield:
        case A64::Exception::SendEvent:
        case A64::Exception::SendEventLocal:
        case A64::Exception::WaitForEvent:
        case A64::Exception::WaitForInterrupt:
            jit_->SetPC(pc + 4);
            return;
        default:
            break;
        }
        uint32_t insn = 0;
        if (in_win(pc)) mem_.read((uint32_t)pc, &insn, 4);
        fprintf(stderr, "[cpu64] exception %d at pc=0x%llx insn=%08x lr=0x%llx\n", (int)e, (unsigned long long)pc, insn,
                (unsigned long long)jit_->GetRegister(30));
        fault_addr = (uint32_t)pc;
        if (on_fault) on_fault((uint32_t)pc, "exception");
    }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return ~0ull; }
    uint64_t GetCNTPCT() override { return 0; }   // wall_clock_cntpct: dynarmic reads the host counter

private:
    mem::GuestMem& mem_;
    bool trace_;
    size_t slot_;
    uint64_t tpidrro_ = 0, tpidr_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> sample_pid_{-1};
    std::atomic<bool> in_run_{false};
    bool precise_ = false;
    unsigned cmw_n_ = 0;
    int64_t cmw_since_ = 0;
    const char* pending_fault_ = nullptr;
    uint64_t sample_tid_ = 0;
    std::shared_ptr<A64::Jit> task_owner_;   // the task's code space (declared before jit_: outlives it)
    std::unique_ptr<A64::Jit> jit_;
    A64::UserConfig base_cfg_{};
};

// Callbacks of the shared code space: its trampolines are thread-agnostic, so route to this thread's Jit.
struct Router64 final : A64::UserCallbacks {
    static DynarmicA64& c() { return *t_cur64; }
    std::optional<uint32_t> MemoryReadCode(uint64_t va) override { return c().MemoryReadCode(va); }
    uint8_t MemoryRead8(uint64_t a) override { return c().MemoryRead8(a); }
    uint16_t MemoryRead16(uint64_t a) override { return c().MemoryRead16(a); }
    uint32_t MemoryRead32(uint64_t a) override { return c().MemoryRead32(a); }
    uint64_t MemoryRead64(uint64_t a) override { return c().MemoryRead64(a); }
    A64::Vector MemoryRead128(uint64_t a) override { return c().MemoryRead128(a); }
    void MemoryWrite8(uint64_t a, uint8_t v) override { c().MemoryWrite8(a, v); }
    void MemoryWrite16(uint64_t a, uint16_t v) override { c().MemoryWrite16(a, v); }
    void MemoryWrite32(uint64_t a, uint32_t v) override { c().MemoryWrite32(a, v); }
    void MemoryWrite64(uint64_t a, uint64_t v) override { c().MemoryWrite64(a, v); }
    void MemoryWrite128(uint64_t a, A64::Vector v) override { c().MemoryWrite128(a, v); }
    bool MemoryWriteExclusive8(uint64_t a, uint8_t v, uint8_t e) override { return c().MemoryWriteExclusive8(a, v, e); }
    bool MemoryWriteExclusive16(uint64_t a, uint16_t v, uint16_t e) override { return c().MemoryWriteExclusive16(a, v, e); }
    bool MemoryWriteExclusive32(uint64_t a, uint32_t v, uint32_t e) override { return c().MemoryWriteExclusive32(a, v, e); }
    bool MemoryWriteExclusive64(uint64_t a, uint64_t v, uint64_t e) override { return c().MemoryWriteExclusive64(a, v, e); }
    bool MemoryWriteExclusive128(uint64_t a, A64::Vector v, A64::Vector e) override { return c().MemoryWriteExclusive128(a, v, e); }
    void InterpreterFallback(uint64_t pc, size_t n) override { c().InterpreterFallback(pc, n); }
    void CallSVC(uint32_t imm) override { c().CallSVC(imm); }
    void ExceptionRaised(uint64_t pc, A64::Exception e) override { c().ExceptionRaised(pc, e); }
    void AddTicks(uint64_t t) override { c().AddTicks(t); }
    uint64_t GetTicksRemaining() override { return c().GetTicksRemaining(); }
    uint64_t GetCNTPCT() override { return c().GetCNTPCT(); }
};

A64::Jit* DynarmicA64::shared_jit(const A64::UserConfig& base) {
    static const bool on = [] { const char* e = getenv("IOSUSER_JIT_SC64"); return !e || atoi(e) != 0; }();
    if (!on || !g_sc64_hi) return nullptr;
    static std::mutex mu;
    static std::unique_ptr<A64::Jit> jit;
    static Router64 router;
    std::lock_guard<std::mutex> g(mu);
    if (!jit) {
        A64::UserConfig c = base;
        c.callbacks = &router;
        c.processor_id_fn = &DynarmicA64::cur_slot;
        c.tpidr_el0 = nullptr;      // emitted code loads TLS through each running Jit's state
        c.tpidrro_el0 = nullptr;
        c.code_cache_size = 4u << 20;
        jit = std::make_unique<A64::Jit>(c);
        fprintf(stderr, "[jit64] shared code space for 0x%llx-0x%llx\n", (unsigned long long)g_sc64_lo, (unsigned long long)g_sc64_hi);
    }
    return jit.get();
}

std::shared_ptr<A64::Jit> DynarmicA64::task_jit(mem::GuestMem& m, const A64::UserConfig& base, bool fresh) {
    static std::mutex mu;
    static std::unordered_map<mem::GuestMem*, std::weak_ptr<A64::Jit>> tasks;
    static Router64 router;
    std::lock_guard<std::mutex> g(mu);
    for (auto it = tasks.begin(); it != tasks.end();) it = it->second.expired() ? tasks.erase(it) : std::next(it);
    if (!fresh) {
        auto it = tasks.find(&m);
        if (it != tasks.end())
            if (auto j = it->second.lock()) return j;
    }
    A64::UserConfig c = base;
    c.callbacks = &router;
    c.processor_id_fn = &DynarmicA64::cur_slot;
    c.tpidr_el0 = nullptr;
    c.tpidrro_el0 = nullptr;
    c.code_cache_size = 256u << 10;
    auto j = std::make_shared<A64::Jit>(c);
    tasks[&m] = j;
    return j;
}

}  // namespace

void set_shared_code_range64(uint64_t lo, uint64_t hi) { g_sc64_lo = lo; g_sc64_hi = hi; }
void set_shared_dyld_range64(uint64_t lo, uint64_t hi) { g_dl64_lo = lo; g_dl64_hi = hi; }

extern "C" size_t dynarmic_jit_reclaim(size_t want);

std::unique_ptr<Cpu> make_dynarmic_a64(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle>, size_t) {
    // A new thread's spaces take their first chunk from the pool: on exhaustion reclaim idle task spaces and
    // retry for up to 10 s (as A32 new_jit does), then give up (the kernel kills only the task that wanted it).
    const auto t0 = std::chrono::steady_clock::now();
    for (unsigned n = 0;; n++) {
        try {
            return std::make_unique<DynarmicA64>(mem, trace);
        } catch (const std::bad_alloc&) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(10)) {
                fprintf(stderr, "[jit64] no code memory for a new thread\n");
                return nullptr;
            }
            dynarmic_jit_reclaim(16u << 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(20u, 1u + n)));
        }
    }
}

}  // namespace cpu
