#pragma once
#include <cstddef>
#include <memory>

#include "cpu/cpu.h"

namespace cpu {

// One exclusive monitor shared by every Jit of a task (LDREX/STREX across guest threads).
// `slots` is the maximum number of live Jits; each Jit gets a unique slot (processor id).
class ExclusiveMonitorHandle;
std::shared_ptr<ExclusiveMonitorHandle> make_exclusive_monitor(size_t slots);

// 32-bit ARM (ARMv7: ARM + Thumb-2 + VFPv3/NEON) through dynarmic's A32 JIT with fastmem.
// Construct it on the host thread that will run it (Apple Silicon JIT write protection is per thread).
std::unique_ptr<Cpu> make_dynarmic_a32(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot);
// arm64 guest threads (cpu/dynarmic_a64.cpp). Same monitor slots as the A32 Jits of the task.
std::unique_ptr<Cpu> make_dynarmic_a64(mem::GuestMem& mem, bool trace, std::shared_ptr<ExclusiveMonitorHandle> monitor, size_t slot);
// arm64 guest PCs in [lo, hi) (full 64-bit VAs: the arm64 dyld shared cache) are identical in every 64-bit task:
// translated once into one code space shared by all A64 Jits (dual-map JIT only; IOSUSER_JIT_SC64=0 turns it off).
void set_shared_code_range64(uint64_t lo, uint64_t hi);
// arm64 dyld's text, run from the shared-cache code space too (same file, same address in every 64-bit task).
void set_shared_dyld_range64(uint64_t lo, uint64_t hi);

// Guest service trap `mcr p15, 3, Rt, c15, c15, 0` (qemu-ios GL device; Rt = guest address of the
// call struct). Runs synchronously on the trapping guest thread with that thread's address space.
// Set once at startup, before any Jit exists; unset = the mcr is a no-op.
using GuestServiceFn = void (*)(mem::GuestMem& mem, uint32_t rt);
void set_guest_service(GuestServiceFn fn);
GuestServiceFn guest_service();
// arm64 guests trap with `svc #kSvcGuestService` instead (x0 = call struct VA, low 32 bits = window offset).
constexpr uint32_t kSvcGuestService = 0x4751;
// arm64 native Metal bridge (`svc #kSvcMetal`, x0 = call struct VA, low 32 bits = window offset).
void set_metal_service(GuestServiceFn fn);
GuestServiceFn metal_service();
constexpr uint32_t kSvcMetal = 0x4d54;
// JIT code pool still full: kill one guest app to free code memory (the kernel picks it). suspended_only: only an
// app the guest has suspended (a background app, as jetsam would pick first); tried after a short wait. Without it
// (after 30 s) any installed app, the front one included. Returns false when there is nothing to kill; with
// suspended_only false the run then ends (code_pool_exhausted).
using PoolVictimFn = bool (*)(bool suspended_only);
void set_pool_victim(PoolVictimFn fn);
// One wait for code memory by a running thread (reclaim, back off; after 30 s the pool victim, as A32 does).
// `n` counts waits since code memory was last there (reset it to 0 then), `since_ticks` is internal state.
void code_memory_wait(unsigned& n, int64_t& since_ticks, const char* what);
// Guest PCs in [lo,hi) hold identical code in every task (dyld shared cache): translate once, share (needs the dual-map JIT).
void set_shared_code_range(uint32_t lo, uint32_t hi);
// armv7 dyld's text: translated in the same cross-task space as the shared cache (kern/kernel.cpp load_image).
void set_shared_dyld_range(uint32_t lo, uint32_t hi);
// A boot mapped a different shared cache (another OS build or device, booted in the same process: the iPhone and Mac
// apps switch firmware without restarting). The cross-task shared-cache JIT space still holds code translated from the
// previous cache at the same guest addresses: it is cleared before the next CPU uses it.
void reset_shared_code();

}  // namespace cpu
