// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <stdint.h>
#include <optional>

namespace FEXCore::Core {
struct InternalThreadState;
}

namespace FEXCore::ArchHelpers::Arm64 {
enum class UnalignedHandlerType {
  ///< Backpatch unaligned access to half-barrier based atomic.
  HalfBarrier,
  ///< Backpatch unaligned access to non-atomic.
  NonAtomic,
};

/**
 * @brief On ARM64 handles an unaligned memory access that the JIT has done.
 *
 * This is an OS agnostic handler where the frontend must provide FEXCore with the information necessary to know if this is safe.
 * This does not check if the PC is within a JIT code buffer, the frontend must provide that safety with `CPUBackend::IsAddressInCodeBuffer`.
 *
 * @param HandleType Type of TSO handling to use.
 * @param ProgramCounter The location in memory for the instruction that did the access
 * @param GPRs The array of GPRs from the signal context. This will be modified and the host context needs to be updated on signal return.
 *
 * @return Returns a value if the unaligned access has been handled with how many bytes to modify the host PC
 * by. FEXCore will return a positive or negative offset depending on internal handling.
 */
[[nodiscard]]
FEX_DEFAULT_VISIBILITY std::optional<int32_t> HandleUnalignedAccess(
  FEXCore::Core::InternalThreadState* Thread, UnalignedHandlerType HandleType, uintptr_t ProgramCounter, uint64_t* GPRs, bool IsJIT = true);

#ifdef __APPLE__
// Tests (fexmac_testing_set_block_placement): while Remainder is 0 to 112 (a multiple of
// 16), every block the translator stores or loads from the code cache starts at an
// address that is Remainder modulo 128 (the M6's cache-line size), so a test can put a
// given instruction pair across a 128-byte line. -1 (the default) leaves placement alone.
// Costs one relaxed load per stored block.
FEX_DEFAULT_VISIBILITY void SetBlockPlacementForTesting(int Remainder);
FEX_DEFAULT_VISIBILITY int GetBlockPlacementForTesting();

// The misaligned back-patch through a stub (Arm64.cpp, "The misaligned back-patch through
// a stub"). Counts since the process started: stubs made, faults that found the stub
// already made by another thread, and accesses emulated because no stub could be made.
FEX_DEFAULT_VISIBILITY void GetBackPatchCounts(uint64_t* Made, uint64_t* Reused, uint64_t* Emulated);
// Tests: called from the fault handler at each step of making a stub (1 stub written,
// 2 stub's instruction cache synchronised, 3 slot patched, 4 slot's cache synchronised).
FEX_DEFAULT_VISIBILITY void SetBackPatchTraceForTesting(void (*Fn)(int Step, uintptr_t Address));
// Tests: whether the ordered load at PC would get a fused copy stub (PC[0] the load, PC[1]
// the store's slot, PC[2] the store).
FEX_DEFAULT_VISIBILITY bool FusedStoreMatchesForTesting(FEXCore::Core::InternalThreadState* Thread, const uint32_t* PC);
// If PC is the access instruction of a stub (and the stub is the one its site's slot
// branches to), the site: the ordered access the stub stands for, with the same registers
// and the same address. Faults in a stub are handled as faults at the site. PC must be
// in this thread's translated code.
FEX_DEFAULT_VISIBILITY std::optional<uintptr_t> BackPatchStubSite(FEXCore::Core::InternalThreadState* Thread, uintptr_t PC);
#endif
} // namespace FEXCore::ArchHelpers::Arm64
