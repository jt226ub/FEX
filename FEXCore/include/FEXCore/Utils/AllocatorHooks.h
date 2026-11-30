// SPDX-License-Identifier: MIT
#pragma once
#include <FEXCore/Utils/CompilerDefs.h>
#include <FEXCore/Utils/EnumOperators.h>
#include <FEXCore/Utils/LogManager.h>

#ifndef _WIN32
#include <stdlib.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#else
#include <malloc.h>
#endif
#include <sys/mman.h>
#else
#define NTDDI_VERSION 0x0A000005
#include <memoryapi.h>
#endif

#include <new>
#include <cstddef>
#include <cstdint>
#include <sys/types.h>

namespace FEXCore::Allocator {
enum class ProtectOptions : uint32_t {
  None = 0,
  Read = (1U << 0),
  Write = (1U << 1),
  Exec = (1U << 2),
};
FEX_DEF_NUM_OPS(ProtectOptions)

enum class THPControl {
  Enable,
  Disable,
};

#ifndef _WIN32
FEX_DEFAULT_VISIBILITY void SetupHooks(size_t PageSize);
#else
using VirtualNamePtr = void (*)(const char*, const void*, size_t);
using VirtualTHPPtr = void (*)(const void*, size_t, THPControl);
struct HookPtrs {
  VirtualNamePtr VirtualName;
  VirtualTHPPtr VirtualTHPControl;
};
FEX_DEFAULT_VISIBILITY void SetupHooks(size_t PageSize, HookPtrs Ptrs);
#endif
FEX_DEFAULT_VISIBILITY void ClearHooks();

#ifdef _WIN32
inline void* VirtualAlloc(void* Base, size_t Size, bool Execute = false, bool Commit = true) {
  // Allocate top-down to avoid polluting the lower VA space, as even on 64-bit some programs (i.e. LuaJIT) require allocations below 4GB.
  DWORD Flags = (Commit ? MEM_COMMIT : 0) | MEM_RESERVE | MEM_TOP_DOWN;
#ifdef ARCHITECTURE_arm64ec
  MEM_EXTENDED_PARAMETER Parameter {};
  if (Execute) {
    Parameter.Type = MemExtendedParameterAttributeFlags;
    Parameter.ULong64 = MEM_EXTENDED_PARAMETER_EC_CODE;
  };
  return ::VirtualAlloc2(nullptr, Base, Size, Flags, Execute ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, Execute ? &Parameter : nullptr,
                         Execute ? 1 : 0);
#else
  return ::VirtualAlloc(Base, Size, Flags, Execute ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE);
#endif
}

inline void* VirtualAlloc(size_t Size, bool Execute = false, bool Commit = true) {
  return VirtualAlloc(nullptr, Size, Execute, Commit);
}

inline void VirtualFree(void* Ptr, size_t Size) {
  ::VirtualFree(Ptr, 0, MEM_RELEASE);
}

inline void VirtualDontNeed(void* Ptr, size_t Size, bool Recommit = true) {
  // Zero the page-aligned region, preserving permissions.
  MEMORY_BASIC_INFORMATION Info;
  ::VirtualQuery(Ptr, &Info, sizeof(Info));
  ::VirtualFree(Ptr, Size, MEM_DECOMMIT);
  if (Recommit) {
    ::VirtualAlloc(Ptr, Size, MEM_COMMIT, Info.Protect);
  }
}

inline bool VirtualProtect(void* Ptr, size_t Size, ProtectOptions options) {
  DWORD prot {PAGE_NOACCESS};

  if (options == ProtectOptions::None) {
    prot = PAGE_NOACCESS;
  } else if (options == ProtectOptions::Read) {
    prot = PAGE_READONLY;
  } else if (options == (ProtectOptions::Read | ProtectOptions::Write)) {
    prot = PAGE_READWRITE;
  } else if (options == (ProtectOptions::Read | ProtectOptions::Exec)) {
    prot = PAGE_EXECUTE_READ;
  } else if (options == (ProtectOptions::Read | ProtectOptions::Write | ProtectOptions::Exec)) {
    prot = PAGE_EXECUTE_READWRITE;
  } else {
    LOGMAN_MSG_A_FMT("Unknown VirtualProtect options combination");
  }

  DWORD OldProt {};
  return ::VirtualProtect(Ptr, Size, prot, &OldProt) != 0;
}

FEX_DEFAULT_VISIBILITY extern VirtualNamePtr VirtualName;
FEX_DEFAULT_VISIBILITY extern VirtualTHPPtr VirtualTHPControl;
#else
using MMAP_Hook = void* (*)(void*, size_t, int, int, int, off_t);
using MUNMAP_Hook = int (*)(void*, size_t);

FEX_DEFAULT_VISIBILITY extern MMAP_Hook mmap;
FEX_DEFAULT_VISIBILITY extern MUNMAP_Hook munmap;
FEX_DEFAULT_VISIBILITY extern void VirtualName(const char* Name, void* Ptr, size_t Size);

// All commit parameters are ignored here, they are unnecessary as Linux supports overcommit

#ifdef __APPLE__
// macOS only grants executable anonymous memory to mappings made with MAP_JIT.
// Writes to such a mapping are then gated per thread by pthread_jit_write_protect_np.
inline constexpr int ExecutableMapFlags = MAP_JIT;
#else
inline constexpr int ExecutableMapFlags = 0;
#endif

inline void* VirtualAlloc(size_t Size, bool Execute = false, bool Commit = true) {
  return FEXCore::Allocator::mmap(nullptr, Size, PROT_READ | PROT_WRITE | (Execute ? PROT_EXEC : 0),
                                  MAP_PRIVATE | MAP_ANONYMOUS | (Execute ? ExecutableMapFlags : 0), -1, 0);
}

inline void* VirtualAlloc(void* Base, size_t Size, bool Execute = false, bool Commit = true) {
  return FEXCore::Allocator::mmap(Base, Size, PROT_READ | PROT_WRITE | (Execute ? PROT_EXEC : 0),
                                  MAP_PRIVATE | MAP_ANONYMOUS | (Execute ? ExecutableMapFlags : 0), -1, 0);
}

inline void VirtualFree(void* Ptr, size_t Size) {
  FEXCore::Allocator::munmap(Ptr, Size);
}
inline void VirtualDontNeed(void* Ptr, size_t Size, bool Recommit = true) {
#ifdef __APPLE__
  // Callers rely on the range reading as zero afterwards: the block lookup cache and the
  // call and return stack are cleared this way. On Linux MADV_DONTNEED guarantees that.
  // On macOS it is only a hint and the old contents stay. Mapping fresh anonymous pages
  // over the range gives the same result natively: zeroed memory, and the old pages
  // returned to the system. Every caller on macOS passes private, readable and writable
  // anonymous memory, which is what the replacement mapping is.
  const uintptr_t PageMask = static_cast<uintptr_t>(::getpagesize()) - 1;
  const bool Aligned = (reinterpret_cast<uintptr_t>(Ptr) & PageMask) == 0 && (Size & PageMask) == 0;
  if (Aligned && ::mmap(Ptr, Size, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == Ptr) {
    return;
  }
  // A range that does not cover whole host pages cannot be remapped without touching
  // its neighbours, so clear it in place.
  ::memset(Ptr, 0, Size);
#else
  ::madvise(reinterpret_cast<void*>(Ptr), Size, MADV_DONTNEED);
#endif
}
inline bool VirtualProtect(void* Ptr, size_t Size, ProtectOptions options) {
  int prot {PROT_NONE};
  if ((options & ProtectOptions::Read) == ProtectOptions::Read) {
    prot |= PROT_READ;
  }
  if ((options & ProtectOptions::Write) == ProtectOptions::Write) {
    prot |= PROT_WRITE;
  }
  if ((options & ProtectOptions::Exec) == ProtectOptions::Exec) {
    prot |= PROT_EXEC;
  }

  return ::mprotect(Ptr, Size, prot) == 0;
}

inline void VirtualTHPControl(const void* Ptr, size_t Size, THPControl Control) {
#ifdef __APPLE__
  // macOS has no transparent huge page hint. This is a performance hint only.
  (void)Ptr;
  (void)Size;
  (void)Control;
#else
  ::madvise(const_cast<void*>(Ptr), Size, Control == THPControl::Enable ? MADV_HUGEPAGE : MADV_NOHUGEPAGE);
#endif
}

#endif

// Grants the calling thread permission to write to executable memory for the
// lifetime of the object.
//
// macOS keeps MAP_JIT memory either writable or executable for each thread, never
// both, and pthread_jit_write_protect_np flips between the two. While one of these
// objects is alive the thread can write translated code but cannot run any, so keep
// the scope tight around the write and flush the instruction cache after it ends.
//
// These must not be nested: the inner object's destructor would end the outer one's
// write permission. Only a register write is involved, so it is safe in a signal
// handler. On other hosts code memory is always writable and this does nothing.
//
// Every write counts, including atomic operations on data kept inside the code buffer,
// such as the lock word in each block's tail. The setting is not saved and restored
// around a signal handler (JITWriteProbe shows this): a handler that uses one of these
// leaves the thread executable when it returns, which is only correct if the code it
// interrupted was not itself inside one. A fault inside a fault handler does not crash
// either: with the signal blocked the thread hangs.
class [[nodiscard]] ScopedJITWrite final {
public:
#ifdef __APPLE__
  ScopedJITWrite() {
    pthread_jit_write_protect_np(0);
  }
  ~ScopedJITWrite() {
    pthread_jit_write_protect_np(1);
  }
#else
  ScopedJITWrite() {}
  ~ScopedJITWrite() {}
#endif
  ScopedJITWrite(const ScopedJITWrite&) = delete;
  ScopedJITWrite& operator=(const ScopedJITWrite&) = delete;
};

// Memory allocation routines to be defined externally.
// This allows to use jemalloc for emulation while using the normal allocator
// for host tools without building FEXCore twice.
void* malloc(size_t size);
void* calloc(size_t n, size_t size);
void* memalign(size_t align, size_t s);
void* valloc(size_t size);
int posix_memalign(void** r, size_t a, size_t s);
void* realloc(void* ptr, size_t size);
void free(void* ptr);
size_t malloc_usable_size(void* ptr);
void* aligned_alloc(size_t a, size_t s);
void aligned_free(void* ptr);

FEX_DEFAULT_VISIBILITY extern void InitializeThread();
// Gives the calling host thread's allocator heap back for reuse (call when the thread
// will not allocate through the core's allocator again, e.g. as it exits).
FEX_DEFAULT_VISIBILITY extern void FinalizeThread();

#ifndef _WIN32
void SetupAllocatorHooks(void* (*)(void* addr, size_t length, int prot, int flags, int fd, off_t offset), int (*)(void* addr, size_t length));
#else
void SetupAllocatorHooks(void (*)(const char* name, const void* address, size_t size));
#endif

struct FEXAllocOperators {
  FEXAllocOperators() = default;

  void* operator new(size_t size) {
    return FEXCore::Allocator::malloc(size);
  }

  void* operator new(size_t size, std::align_val_t align) {
    return FEXCore::Allocator::aligned_alloc(static_cast<size_t>(align), size);
  }

  void operator delete(void* ptr) {
    return FEXCore::Allocator::free(ptr);
  }

  void operator delete(void* ptr, std::align_val_t align) {
    return FEXCore::Allocator::aligned_free(ptr);
  }
};
} // namespace FEXCore::Allocator
