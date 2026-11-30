// SPDX-License-Identifier: MIT
#include <FEXCore/Utils/GuardedCopy.h>

#include <cstring>

#if defined(__APPLE__) && defined(__aarch64__)
extern "C" {
// The loads between the two labels are the only instructions that may fault; nothing
// before or after them needs undoing (no stack, no lock), so the fixup just returns 0.
bool FEXCoreGuardedCopy(void* Dst, const void* Src, size_t Size);
extern const char FEXCoreGuardedCopyLoadBegin[];
extern const char FEXCoreGuardedCopyLoadEnd[];
extern const char FEXCoreGuardedCopyFixup[];
}

asm(R"(
  .text
  .p2align 4
  .globl _FEXCoreGuardedCopy
  .private_extern _FEXCoreGuardedCopy
_FEXCoreGuardedCopy:
  cbz x2, 3f
  cmp x2, #8
  b.lo 2f
  .globl _FEXCoreGuardedCopyLoadBegin
  .private_extern _FEXCoreGuardedCopyLoadBegin
_FEXCoreGuardedCopyLoadBegin:
1:
  ldr x3, [x1], #8
  str x3, [x0], #8
  sub x2, x2, #8
  cmp x2, #8
  b.hs 1b
  cbz x2, 3f
2:
  ldrb w3, [x1], #1
  strb w3, [x0], #1
  subs x2, x2, #1
  b.ne 2b
  .globl _FEXCoreGuardedCopyLoadEnd
  .private_extern _FEXCoreGuardedCopyLoadEnd
_FEXCoreGuardedCopyLoadEnd:
3:
  mov w0, #1
  ret
  .globl _FEXCoreGuardedCopyFixup
  .private_extern _FEXCoreGuardedCopyFixup
_FEXCoreGuardedCopyFixup:
  mov w0, #0
  ret
)");

namespace FEXCore::Utils {
bool GuardedCopy(void* Dst, const void* Src, size_t Size) {
  return FEXCoreGuardedCopy(Dst, Src, Size);
}
bool IsGuardedCopyFault(uint64_t PC) {
  return PC >= reinterpret_cast<uint64_t>(FEXCoreGuardedCopyLoadBegin) && PC < reinterpret_cast<uint64_t>(FEXCoreGuardedCopyLoadEnd);
}
uint64_t GuardedCopyFixupAddress() {
  return reinterpret_cast<uint64_t>(FEXCoreGuardedCopyFixup);
}
} // namespace FEXCore::Utils
#else
namespace FEXCore::Utils {
bool GuardedCopy(void* Dst, const void* Src, size_t Size) {
  memcpy(Dst, Src, Size);
  return true;
}
bool IsGuardedCopyFault(uint64_t) {
  return false;
}
uint64_t GuardedCopyFixupAddress() {
  return 0;
}
} // namespace FEXCore::Utils
#endif
