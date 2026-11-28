// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

namespace FEXCore::CPUID {
struct FunctionResults {
  uint32_t eax, ebx, ecx, edx;
};

struct XCRResults {
  uint32_t eax, edx;
};

#ifdef __APPLE__
// The logical CPU number the guest thread running on this host thread is told it runs on
// (leaf 1's APIC id, the x2APIC id of leaves 0xB and 0x1F). macOS has no public interface
// for the CPU a thread is on, and a guest wants a stable number below the CPU count, so
// the embedder assigns one per guest thread and sets it here before running it
// (rdtscp and rdpid read the same number from CpuStateFrame::VirtualCPU). Default 0.
void SetHostThreadVirtualCPU(uint32_t CPU);
#endif
} // namespace FEXCore::CPUID
