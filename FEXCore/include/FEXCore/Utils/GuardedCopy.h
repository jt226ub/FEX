// SPDX-License-Identifier: MIT
#pragma once

#include <cstddef>
#include <cstdint>

namespace FEXCore::Utils {
// Copies Size bytes of memory another agent may make inaccessible at any moment (guest
// code that an embedder may protect or unmap while it is being translated). Returns
// false, with Dst partly written, if a byte could not be read.
//
// On macOS arm64 the loads are plain loads at known addresses: a fault handler that sees
// a SIGSEGV or SIGBUS with its pc in [GuardedCopyLoadBegin, GuardedCopyLoadEnd) resumes at
// GuardedCopyFixup, which returns false (IsGuardedCopyFault, GuardedCopyFixupAddress).
// Without such a handler a fault ends the process as an ordinary read would. Elsewhere it
// is memcpy, as before.
bool GuardedCopy(void* Dst, const void* Src, size_t Size);

bool IsGuardedCopyFault(uint64_t PC);
uint64_t GuardedCopyFixupAddress();
} // namespace FEXCore::Utils
