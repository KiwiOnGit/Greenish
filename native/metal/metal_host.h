#pragma once
#include <cstdint>
#include <memory>

namespace mem { class GuestMem; }
namespace gfx { class Gfx; }

namespace metal {

// Initialize the host Metal bridge and attach it to Gfx (for IOSurface-backed MTLTextures).
void init(std::shared_ptr<gfx::Gfx> gfx);

// Dispatch one guest Metal call from `svc #0x4d54` (cpu::kSvcMetal).
void dispatch(mem::GuestMem& mem, uint32_t call_addr);

}  // namespace metal
