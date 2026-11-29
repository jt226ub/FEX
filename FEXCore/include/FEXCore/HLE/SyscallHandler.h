// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <optional>

#include <FEXCore/Core/CodeCache.h>
#include <FEXCore/IR/IR.h>
#include <FEXCore/fextl/string.h>

namespace FEXCore::Context {
class Context;
}

namespace FEXCore::Core {
struct InternalThreadState;
struct CpuStateFrame;
} // namespace FEXCore::Core

namespace FEXCore::HLE {
struct ExecutableRangeInfo {
  uint64_t Base;
  uint64_t Size;
  bool Writable;
#ifdef __APPLE__
  // The code in the range can change without the frontend's host learning of it (fexmac:
  // a page the guest may not write sharing a host page with one it may, so the host
  // cannot write-protect it for the guest), so every block from it checks its guest bytes
  // before each instruction (ForceFullSMCDetection). Part of the code cache key.
  bool CheckCode {};
#endif
};

class SyscallHandler;
class SourcecodeResolver;

class SyscallHandler {
public:
  virtual ~SyscallHandler() = default;

  virtual void HandleSyscall(FEXCore::Core::CpuStateFrame* Frame) = 0;

  virtual void MarkGuestExecutableRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) {}
  virtual void InvalidateGuestCodeRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Start, uint64_t Length) {}
  virtual void MarkOvercommitRange(uint64_t Start, uint64_t Length) {}
  virtual void UnmarkOvercommitRange(uint64_t Start, uint64_t Length) {}
  virtual ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState* Thread, uint64_t Address) = 0;
#ifdef __APPLE__
  // A value that changes whenever an answer of QueryGuestExecutableRange may have changed
  // without an invalidation of the range (the macOS embedding library: a context's second
  // guest thread makes guest-writable code byte-checked). The frontend keeps the answer
  // across blocks while it stays the same. 0: never changes.
  virtual uint64_t ExecutableRangeEpoch() {
    return 0;
  }
#endif
  virtual std::optional<ExecutableFileSectionInfo> LookupExecutableFileSection(Core::InternalThreadState* Thread, uint64_t GuestAddr) = 0;

  virtual void PreCompile() {}

  virtual SourcecodeResolver* GetSourcecodeResolver() {
    return nullptr;
  }

  virtual void SleepThread(FEXCore::Context::Context* CTX, FEXCore::Core::CpuStateFrame* Frame) {}

  // Host-call points (the macOS embedding library). A host-call point is a guest address
  // whose translation is a call to a host function followed by a return to the guest,
  // whatever bytes (if any) are mapped there. HostCallAt returns the non-zero value the
  // translation passes to that function (see HostCallThunkName), or 0 for an ordinary
  // address. The frontend ends a block before a host-call point, never follows a branch
  // into one, and the code cache refuses a translation whose guest code spans one
  // (HostCallInRange: any point in [Begin, End)). Both are called with the core's code
  // invalidation lock held (shared), and the answers only change with it held exclusively.
  virtual uint64_t HostCallAt(uint64_t Address) {
    return 0;
  }
  virtual bool HostCallInRange(uint64_t Begin, uint64_t End) {
    return false;
  }
};

// The thunk name (IR Thunk op) under which a host-call point's translation calls the
// frontend's host-call entry: the ThunkHandler of a frontend with host-call points
// resolves exactly this name. Its argument is HostCallAt's value.
inline constexpr uint8_t HostCallThunkName[32] = {'f', 'e', 'x', 'm', 'a', 'c', ' ', 'h', 'o', 's', 't', ' ', 'c', 'a', 'l', 'l'};
} // namespace FEXCore::HLE
